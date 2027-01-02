// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/AudioChannel.hpp>
#include <algorithm>

namespace aa::ipc::audio {
namespace {
U64 distance(U64 a, U64 b) { return a > b ? a - b : b - a; }
bool offset_within(U64 mapped, U64 arrival, U64 ref_mapped, U64 ref_arrival, U64 limit) {
    const bool neg = mapped < arrival, ref_neg = ref_mapped < ref_arrival;
    const U64 mag = distance(mapped, arrival), ref_mag = distance(ref_mapped, ref_arrival);
    return neg == ref_neg ? distance(mag, ref_mag) <= limit
                          : mag <= limit && ref_mag <= limit - mag;
}
constexpr U64 jump = 40 * ms;
constexpr U64 fit = 250 * ms;
} // namespace
U64 Timing::boundary(U32 offset, U32 frames) const {
    return frames && offset <= frames ? content + U64(span) * offset / frames : 0;
}
void Clock::stop(Byte role) {
    if (valid_role(role))
        lanes_[role].running = false;
}
std::optional<Timing> Clock::stamp(Byte role, U64 us, U64 arrival, U32 frames) {
    if (role > 3 || bool(role) != bool(frames) || frames > largest(role))
        return {};
    auto next = *this;
    auto result = next.map(role, us, arrival, frames);
    if (result)
        *this = next;
    return result;
}
std::optional<Timing> Clock::map(Byte role, U64 us, U64 arrival, U32 frames) {
    auto &lane = lanes_[role];
    Timing t;
    U64 mapped = 0;
    bool usable = us != 0;
    if (us) {
        bool reset = false;
        if (epoch_) {
            auto delta = distance(us, anchor_us_);
            if (delta > UINT64_MAX / 1000)
                return {};
            delta *= 1000;
            const bool negative = us < anchor_us_ && delta > anchor_ns_;
            if (us > anchor_us_ && delta > UINT64_MAX - anchor_ns_)
                return {};
            mapped = us >= anchor_us_ ? anchor_ns_ + delta : negative ? 0 : anchor_ns_ - delta;
            if (lane.joining &&
                (negative || !offset_within(mapped, arrival, ref_mapped_, ref_arrival_, fit))) {
                // A straggler from the old clock cannot become the anchor.
                reset = lane.last_us > us && lane.last_us - us > jump / 1000;
                usable = reset;
            } else if (negative || (lane.known && lane.running && mapped < lane.next &&
                                    lane.next - mapped > jump)) {
                reset = true;
            }
        }
        if (!epoch_ || reset) {
            if (epoch_ == UINT64_MAX)
                return {};
            ++epoch_;
            anchor_us_ = us;
            anchor_ns_ = arrival;
            mapped = arrival;
            if (reset) {
                t.reset = true;
                for (auto &other : lanes_) {
                    other.joining = true;
                    other.known = false;
                    other.running = false;
                    other.next = 0;
                }
            }
        }
        if (usable) {
            ref_mapped_ = mapped;
            ref_arrival_ = arrival;
            lane.joining = false;
            lane.last_us = us;
        }
    }
    if (!role) {
        if (usable) {
            lane.known = lane.running = true;
            lane.next = mapped;
            t.epoch = epoch_;
            t.content = mapped;
        }
        return t;
    }
    const bool continuing = lane.running && lane.known;
    if (!continuing && !usable) {
        lane.running = true;
        lane.known = false;
        return t;
    }
    if (lane.running && !lane.known)
        t.reason = 4;
    t.epoch = epoch_;
    t.content = continuing ? lane.next : std::max(mapped, lane.next);
    if (continuing && usable && mapped > lane.next && mapped - lane.next > jump) {
        t.reason = 5;
        t.gap = mapped - lane.next;
        t.content = mapped;
    }
    const U64 nominal = U64(frames) * 1000 * ms / rate(role);
    const auto pull = usable ? std::min(distance(mapped, t.content), nominal / 200) : 0;
    t.span = static_cast<U32>(mapped > t.content ? nominal + pull : nominal - pull);
    if (t.content > UINT64_MAX - t.span)
        return {};
    lane.running = lane.known = true;
    lane.next = t.content + t.span;
    return t;
}
} // namespace aa::ipc::audio
