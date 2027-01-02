// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/AudioChannel.hpp>
#include <algorithm>

namespace aa::ipc::audio {
namespace {
U32 chunk(Byte role) { return role == 1 ? 256 : 512; }
U32 charge(Byte role, U32 frames) { return (frames + chunk(role) - 1) / chunk(role); }
} // namespace
Ledger::Ledger(U32 capacity) : capacity_(capacity) {}
const Budget &Ledger::budget(Byte role) const { return roles_[valid_role(role) ? role : 0]; }
const Stream *Ledger::find(U64 id) const {
    auto i = entries_.find(id);
    return i == entries_.end() ? nullptr : &i->second;
}
bool Ledger::pressure(Byte role) const {
    if (!valid_role(role))
        return false;
    const auto &r = roles_[role];
    return 4 * r.totals.held() >= 3 * capacity_ * (rate(role) / 1000) || 4 * r.records >= 3 * record_limit;
}
bool Ledger::submit(Byte role, U64 id, U32 frames) {
    if (!valid_role(role) || !id || !frames || frames > largest(role) || capacity_ < 2000 ||
        capacity_ > 10000)
        return false;
    auto &r = roles_[role];
    const bool fresh = id > highest_;
    const auto *old = find(id);
    if (!fresh && (!old || id != r.latest || old->ended))
        return false;
    const auto cost = charge(role, frames) + (fresh ? 2U : 0U);
    const U64 room = capacity_ * (rate(role) / 1000);
    if (2 * r.totals.held() <= room && 2 * r.records <= record_limit)
        r.full = false;
    if (r.totals.held() + frames > room || r.records + cost > record_limit)
        r.full = true;
    if (r.full) {
        r.overflow += frames;
        return false;
    }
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
        cancel_unsent(s, s.sent);
        fold(s.id);
    }
    return true;
}
void Ledger::cancel_unsent(Entry &s, U64 sent) {
    auto &r = roles_[s.role];
    const U64 rest = s.counts.submitted - sent - s.counts.aa_cancel;
    s.counts.aa_cancel += rest;
    r.totals.aa_cancel += rest;
    for (; !s.boundaries.empty() && s.boundaries.back() > sent; s.boundaries.pop_back())
        --r.records;
}
void Ledger::retire() {
    retiring_ = true;
    for (auto i = entries_.begin(); i != entries_.end();) {
        auto &s = (i++)->second;
        if (s.started)
            continue;
        s.counts.aa_cancel = s.counts.submitted;
        roles_[s.role].totals.aa_cancel += s.counts.aa_cancel;
        fold(s.id);
    }
}
bool Ledger::next_session() {
    if (!retiring_ || std::any_of(roles_.begin(), roles_.end(), [](const Role &r) { return r.active != 0; }))
        return false;
    input_ = {};
    for (auto &r : roles_)
        r.epoch = 0;
    retiring_ = shutdown_ = false;
    return true;
}
void Ledger::shutdown_write() {
    if (!retiring_)
        retire();
    shutdown_ = true;
    // Nothing more will be sent, and the next session may need the room.
    for (auto &[id, s] : entries_)
        if (s.started)
            cancel_unsent(s, s.sent);
}
void Ledger::close(U64 id, U64 intent) {
    if (!retiring_)
        retire();
    for (auto i = entries_.begin(); i != entries_.end();) {
        auto &s = (i++)->second;
        if (!s.started)
            continue;
        auto &c = s.counts;
        auto &t = roles_[s.role].totals;
        cancel_unsent(s, s.id == id && !shutdown_ ? std::clamp(intent, s.sent, c.submitted) : s.sent);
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
