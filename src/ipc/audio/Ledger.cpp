// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/AudioChannel.hpp>
#include <algorithm>

namespace aa::ipc::audio {
namespace {
U32 chunk(Byte role) { return role == 1 ? 256 : 512; }
U32 charge(Byte role, U32 frames) { return (frames + chunk(role) - 1) / chunk(role); }
} // namespace
Ledger::Ledger(U32 capacity, U32 window) : capacity_(capacity), window_(window) {}
const Budget &Ledger::budget(Byte role) const { return roles_[valid_role(role) ? role : 0]; }
const Stream *Ledger::find(U64 id) const {
    auto i = entries_.find(id);
    return i == entries_.end() ? nullptr : &i->second;
}
bool Ledger::room(Byte role) const {
    const auto &r = roles_[role];
    return r.totals.held() + window_ * largest(role) <= capacity_ * (rate(role) / 1000) &&
           r.records + window_ * (2 + charge(role, largest(role))) <= record_limit;
}
bool Ledger::pressure(Byte role) const {
    if (!valid_role(role))
        return false;
    const auto &r = roles_[role];
    return 4 * r.totals.held() >= 3 * (capacity_ * (rate(role) / 1000) - window_ * largest(role)) ||
           4 * r.records >= 3 * (record_limit - window_ * (2 + charge(role, largest(role))));
}
bool Ledger::submit(Byte role, U64 id, U32 frames, U64 now) {
    if (retiring_ || !valid_role(role) || !id || !frames || frames > largest(role) ||
        capacity_ < 2000 || capacity_ > 10000 || (window_ != 1 && window_ != 4))
        return false;
    auto &r = roles_[role];
    const bool fresh = id > highest_;
    const auto *old = find(id);
    if (!fresh && (!old || id != r.latest || old->ended))
        return false;
    const auto cost = charge(role, frames) + (fresh ? 2U : 0U);
    if (r.owed == window_ || r.totals.submitted > UINT64_MAX - frames ||
        r.totals.held() + frames > capacity_ * (rate(role) / 1000) ||
        r.records + cost > record_limit)
        return false;
    auto &s = entries_[id];
    s.role = role;
    s.id = id;
    highest_ = std::max(highest_, id);
    r.latest = id;
    for (U32 i = chunk(role); i < frames; i += chunk(role))
        s.boundaries.push_back(s.counts.submitted + i);
    s.counts.submitted += frames;
    s.boundaries.push_back(s.counts.submitted);
    s.deliveries.push_back(s.counts.submitted);
    r.totals.submitted += frames;
    r.records += cost;
    ++r.owed;
    if (!room(role) && !r.since) {
        r.since = now;
        r.withheld = true;
    }
    return true;
}
bool Ledger::credit(Byte role, U64 now) {
    if (!valid_role(role))
        return false;
    auto &r = roles_[role];
    if (!r.owed || (!retiring_ && !room(role)))
        return false;
    --r.owed;
    if (r.since && now >= *r.since)
        r.withheld_ns += now - *r.since;
    r.since.reset();
    return true;
}
bool Ledger::can_start(Byte role) const {
    return valid_role(role) && !retiring_ && roles_[role].active < stream_limit;
}
bool Ledger::sent(const Block &b, U32 payload) {
    auto i = entries_.find(b.stream);
    if (shutdown_ || i == entries_.end() || i->second.role != b.role)
        return false;
    auto &s = i->second;
    if (b.kind == start && !can_start(b.role))
        return false;
    if (b.kind == pcm &&
        (retiring_ || s.deliveries.empty() || b.frames > s.deliveries.front() - s.sent ||
         bool(b.flags & 2) != (s.sent + b.frames == s.deliveries.front())))
        return false;
    if (b.kind == end &&
        ((!s.deliveries.empty() && !retiring_) || ((b.reason == 2 || b.reason == 3) && !retiring_)))
        return false;
    if (!input_.accept(b, payload))
        return false;
    if (b.kind == start) {
        s.started = true;
        s.epoch = b.epoch;
        roles_[b.role].epoch = std::max(roles_[b.role].epoch, b.epoch);
        ++roles_[b.role].active;
    }
    if (b.kind == pcm) {
        s.sent += b.frames;
        if (b.flags & 2)
            s.deliveries.pop_front();
    }
    if (b.kind == end) {
        s.ended = true;
        s.reason = b.reason;
    }
    return true;
}
bool Ledger::knows(Byte role, U64 epoch) const {
    return valid_role(role) && epoch && epoch <= roles_[role].epoch;
}
void Ledger::fold(U64 id) {
    auto &s = entries_.at(id);
    auto &r = roles_[s.role];
    r.records -= static_cast<U32>(2 + s.boundaries.size());
    if (s.started)
        --r.active;
    if (recent_.size() == 32)
        recent_.pop_front();
    recent_.push_back(std::move(s));
    entries_.erase(id);
}
bool Ledger::report(const Position &p) {
    auto i = entries_.find(p.stream);
    if (i == entries_.end() || !valid_record(p, 1024))
        return false;
    auto &s = i->second;
    auto &c = s.counts;
    const bool final = p.flags & 2;
    if (!s.started || p.role != s.role || p.received < s.received || p.received > s.sent ||
        p.presented < c.presented || p.unknown < c.output_lost || p.cancelled < c.output_cancel ||
        (p.cancelled && !retiring_) || (p.unknown > c.output_lost && (p.flags & 1)) ||
        (final && !s.ended && !shutdown_) || (final && p.received != s.sent))
        return false;
    auto &r = roles_[s.role];
    if (p.unknown > c.output_lost && s.losses.size() < loss_limit)
        s.losses.push_back({p.presented + c.output_lost, p.unknown - c.output_lost});
    r.totals.presented += p.presented - c.presented;
    r.totals.output_lost += p.unknown - c.output_lost;
    r.totals.output_cancel += p.cancelled - c.output_cancel;
    c.presented = p.presented;
    c.output_lost = p.unknown;
    c.output_cancel = p.cancelled;
    s.received = p.received;
    while (!s.boundaries.empty() && s.boundaries.front() <= p.presented + p.unknown + p.cancelled) {
        --r.records;
        s.boundaries.pop_front();
    }
    if (final) {
        c.aa_cancel = c.submitted - s.sent;
        r.totals.aa_cancel += c.aa_cancel;
        fold(s.id);
    }
    return true;
}
void Ledger::retire() { retiring_ = true; }
bool Ledger::next_session() {
    if (!retiring_ || !entries_.empty() ||
        std::any_of(roles_.begin(), roles_.end(), [](const Role &r) { return r.owed != 0; }))
        return false;
    input_ = {};
    for (auto &r : roles_)
        r.epoch = 0;
    retiring_ = shutdown_ = false;
    return true;
}
bool Ledger::set_window(U32 window) {
    if ((window != 1 && window != 4) || !entries_.empty() ||
        std::any_of(roles_.begin(), roles_.end(), [](const Role &r) { return r.owed != 0; }))
        return false;
    window_ = window;
    return true;
}
U64 Ledger::withheld_ns(Byte role, U64 now) const {
    const auto &r = roles_[valid_role(role) ? role : 0];
    return r.withheld_ns + (r.since && now > *r.since ? now - *r.since : 0);
}
void Ledger::shutdown_write() {
    retire();
    shutdown_ = true;
}
void Ledger::close(U64 id, U64 intent) {
    retire();
    while (!entries_.empty()) {
        auto &s = entries_.begin()->second;
        auto &c = s.counts;
        auto &t = roles_[s.role].totals;
        auto possible = s.id == id ? std::clamp(intent, s.sent, c.submitted) : s.sent;
        c.aa_cancel = c.submitted - possible;
        t.aa_cancel += c.aa_cancel;
        c.unreported = c.held();
        t.unreported += c.unreported;
        fold(s.id);
    }
}
bool Reports::accept(const Record &record, Ledger &ledger) {
    if (!valid_record(record, expected_.payload))
        return false;
    if (!sequence_) {
        auto a = std::get_if<Attach>(&record);
        if (!a || *a != expected_)
            return false;
    } else if (auto p = std::get_if<Position>(&record)) {
        if (p->sequence != sequence_ + 1 ||
            (p->generation == generation_ && route_ && (p->flags & 1) && route_ != p->route) ||
            !ledger.report(*p))
            return false;
        if (p->generation > generation_) {
            generation_ = p->generation;
            route_ = 0;
        }
        if (p->generation == generation_ && (p->flags & 1))
            route_ = p->route;
    } else if (auto s = std::get_if<Schedule>(&record)) {
        if (s->sequence != sequence_ + 1 || s->generation < generation_ ||
            (s->count && !ledger.knows(s->role, s->epoch)) ||
            (s->generation == generation_ && s->count && route_ && s->route != route_))
            return false;
        if (s->generation > generation_) {
            generation_ = s->generation;
            route_ = 0;
        }
        if (s->count)
            route_ = s->route;
    } else
        return false;
    ++sequence_;
    return true;
}
} // namespace aa::ipc::audio
