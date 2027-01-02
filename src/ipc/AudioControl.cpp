// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/AudioControl.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <new>
#include <sys/socket.h>

namespace aa::ipc {

using namespace audio;

namespace {

constexpr U32 kLoss = 3; // AAP focus state
constexpr U32 kRelease = 4; // AAP focus request
constexpr std::size_t kGrantBytes = 48 * 1024; // of the 64 KiB a reply may have
constexpr auto kPressureQuiet = std::chrono::milliseconds{500};
constexpr std::array<std::string_view, 4> kRoles{"", "media", "guidance", "system"};

constexpr U32 frame_bytes(Byte role) { return role == 1 ? 4 : 2; }

U64 ns(AudioControl::Time time) {
    return static_cast<U64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());
}

std::optional<U32> decimal(std::string_view text, U32 low, U32 high) {
    U32 value{};
    const auto end = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || stop != end || (text.size() > 1 && text.front() == '0') ||
        value < low || value > high)
        return {};
    return value;
}

// §2.2: exactly these two terms. idle_hold_ms is for the video follower (PR 4).
std::optional<U32> capacity_term(const std::map<std::string, std::string>& terms) {
    const auto capacity = terms.find("capacity_ms"), hold = terms.find("idle_hold_ms");
    if (terms.size() != 2 || capacity == terms.end() || hold == terms.end() ||
        !decimal(hold->second, 0, 300))
        return {};
    return decimal(capacity->second, 2000, 10000);
}

} // namespace

void AudioControl::bind(ResourceGrantCore& grants, std::function<void(AudioEvent)> emit,
                        std::function<Time()> clock) {
    grants_ = &grants;
    emit_ = std::move(emit);
    clock_now_ = std::move(clock);
}

// --- Grants ---------------------------------------------------------------

core::Result<std::uint64_t> AudioControl::grant(
    core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t want_id,
    std::uint64_t replaces, const std::map<std::string, std::string>& terms, Time now) {
    if (incarnation != grants_->incarnation()) return Error{ErrorCode::ipc_stale_incarnation};
    const auto capacity = capacity_term(terms);
    if (!capacity) return Error{ErrorCode::ipc_malformed_request};
    auto before = std::move(reserved_);
    try {
        reserved_ = std::make_unique<Flow>();
        reserved_->registration = registration;
        reserved_->capacity_ms = *capacity;
        for (Byte role = 1; role <= 3; ++role)
            reserved_->lanes[role].memory.resize(std::size_t{*capacity} * (rate(role) / 1000) *
                                                 frame_bytes(role));
    } catch (const std::bad_alloc&) {
        reserved_ = std::move(before);
        return Error{ErrorCode::ipc_queue_full};
    }
    // Emits `granted`, and so takes the reservation, unless an old hold has to
    // be proven first.
    auto number = grants_->grant_resource(registration, incarnation, "audio", want_id, replaces,
                                          terms, now);
    if (!number) reserved_ = std::move(before);
    else if (reserved_) reserved_->grant = number.value();
    return number;
}

void AudioControl::resource_changed(const ResourceChangedEvent& event) {
    if (event.resource != ResourceKind::audio || !event.number) return;
    if (event.state == ResourceState::released && reserved_ && reserved_->grant == event.number)
        reserved_.reset(); // the waiting replacement was cancelled
    if (event.state != ResourceState::granted || (flow_ && flow_->grant == event.number) ||
        !reserved_)
        return;
    flow_ = std::move(reserved_);
    flow_->grant = event.number;
    auto& kept = records_.emplace(event.number, Record{flow_->capacity_ms}).first->second;
    (void)kept.ledger.set_window(window_);
    while (records_.size() > kGrantsKept) records_.erase(records_.begin());
}

core::Result<AudioEndpoint> AudioControl::open(
    core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t grant,
    std::uint64_t session, std::uint32_t version, std::uint32_t max_payload, Time now) {
    if (incarnation != grants_->incarnation()) return Error{ErrorCode::ipc_stale_incarnation};
    if (version != kVersion || !payload_ok(max_payload))
        return Error{ErrorCode::ipc_malformed_request};
    poll(now); // settle an attempt or an EOF that is already due
    if (!live() || flow_->grant != grant || flow_->registration != registration || !session_ ||
        session != session_ || endpoint_ || retiring_ || grants_->barrier_raised() ||
        grants_->state_of(ResourceKind::audio) != ResourceState::granted)
        return Error{ErrorCode::ipc_stale_state};
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair) != 0)
        return Error{ErrorCode::transport_io};
    SharedFd ours{pair[0]}, theirs{pair[1]};
    const int size = 64 * 1024;
    (void)::setsockopt(ours.get(), SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
    auto fence = grants_->begin_acquire(ResourceKind::audio, now);
    if (!fence) return Error{ErrorCode::ipc_stale_state};
    const Attach expected{max_payload, 1, incarnation, grant, session};
    endpoint_.emplace(Endpoint{ours, fence.value(), expected, Reports{expected}, now + kAttachLimit});
    return AudioEndpoint{theirs, kVersion, max_payload};
}

// --- Sessions and sound from the phone --------------------------------------

std::uint64_t AudioControl::begin_session(std::uint32_t window, Time now) {
    end_session(0, now);
    session_ = ++last_session_;
    window_ = window;
    clock_ = {};
    if (live() && !retiring_) (void)record().ledger.set_window(window_);
    set_state("unattached", "session_started");
    return session_;
}

std::uint64_t AudioControl::begin_session(std::uint32_t window, Time now, AudioPhone phone) {
    end_session(0, now); // the last one still speaks to its own phone
    phone_ = std::move(phone);
    return begin_session(window, now);
}

void AudioControl::end_session(std::uint64_t session, Time now) {
    if (!session_ || (session && session != session_)) return;
    set_state("unattached", "session_ended");
    session_ = 0; // from here credits and focus have nowhere to go
    request_.reset();
    focus_out_.reset();
    waive_waiting(false);
    if (!live() || retiring_) return;
    if (endpoint_) {
        (void)grants_->end_use(endpoint_->fence, now);
    } else {
        retire(3, now);
        (void)settled();
    }
}

void AudioControl::registration_ended(Time now) {
    end_session(0, now);
    left_behind_ = endpoint_ && endpoint_->attached ? endpoint_->expected.grant : 0;
}

void AudioControl::waive(Byte role, const Delivery& delivery, bool credited) {
    ungranted_[role] += delivery.frames;
    if (credited) phone_.credit(role, delivery.token);
}

void AudioControl::waive_waiting(bool credited) {
    if (!flow_) return;
    for (Byte role = 1; role <= 3; ++role) {
        for (const auto& item : flow_->lanes[role].waiting)
            if (const auto* delivery = std::get_if<Delivery>(&item))
                waive(role, *delivery, credited);
        flow_->lanes[role].waiting.clear();
    }
}

bool AudioControl::deliver(std::uint64_t session, Byte role, std::uint64_t token,
                           std::uint64_t phone_us, Bytes pcm, Time now, Time arrived) {
    if (!valid_role(role) || pcm.empty() || pcm.size() % frame_bytes(role) ||
        pcm.size() / frame_bytes(role) > largest(role))
        return false;
    Delivery item;
    item.token = token;
    item.phone_us = phone_us;
    item.arrival = ns(std::min(now, arrived));
    item.frames = static_cast<U32>(pcm.size() / frame_bytes(role));
    if (!session_ || session != session_) {
        waive(role, item, false);
        return true;
    }
    // Only a phone that ignores its credit window gets here. Nothing has
    // changed yet. The ENDs between deliveries are at most one more.
    if (live()) {
        const auto& waiting = flow_->lanes[role].waiting;
        const auto deliveries = std::count_if(waiting.begin(), waiting.end(), [](const auto& entry) {
            return std::holds_alternative<Delivery>(entry);
        });
        if (static_cast<std::size_t>(deliveries) >= kMaxWaiting) return false;
    }
    const auto timing = clock_.stamp(role, phone_us, item.arrival, item.frames);
    if (!timing) return false;
    item.timing = *timing;
    if (!live()) {
        waive(role, item, true);
        return true;
    }
    if (timing->reset)
        for (Byte other = 1; other <= 3; ++other) end_stream(other, 4);
    else if (timing->reason)
        end_stream(role, timing->reason);
    if (timing->reason == 5) {
        ++record().stats[role].suspected;
        record().stats[role].suspected_ns += timing->gap;
    }
    item.pcm.assign(pcm.begin(), pcm.end());
    flow_->lanes[role].waiting.emplace_back(std::move(item));
    admit(now);
    send();
    return true;
}

void AudioControl::stop(std::uint64_t session, Byte role, Time now) {
    if (!session_ || session != session_ || !valid_role(role)) return;
    clock_.stop(role);
    if (!live()) return;
    end_stream(role, 1);
    admit(now);
    send();
}

// Kept in order with the sound that still waits. One END is enough.
void AudioControl::end_stream(Byte role, U32 reason) {
    auto& lane = flow_->lanes[role];
    if (lane.waiting.empty() ? lane.open : std::holds_alternative<Delivery>(lane.waiting.back()))
        lane.waiting.emplace_back(reason);
}

// Takes waiting sound into the grant's budget, in order, then returns what
// credit there is room for. Sound that doesn't fit waits with its credit unpaid.
void AudioControl::admit(Time now) {
    if (!live() || retiring_) return;
    auto& ledger = record().ledger;
    for (Byte role = 1; role <= 3; ++role) {
        auto& lane = flow_->lanes[role];
        while (!lane.waiting.empty()) {
            if (const auto* end = std::get_if<U32>(&lane.waiting.front())) {
                if (lane.open) lane.streams.back().end = *end;
                lane.open = false;
                lane.waiting.pop_front();
                continue;
            }
            auto& item = std::get<Delivery>(lane.waiting.front());
            const U64 stream = lane.open ? lane.streams.back().id : next_stream_;
            if (!ledger.submit(role, stream, item.frames, ns(now))) {
                // A dead channel's credits still count until there is room.
                if (!ledger.credit(role, ns(now))) break;
                phone_.credit(role, lane.owed.front());
                lane.owed.pop_front();
                continue;
            }
            if (!lane.open) {
                lane.streams.emplace_back().id = next_stream_++;
                lane.open = true;
            }
            for (const Byte byte : item.pcm) lane.memory[lane.written++ % lane.memory.size()] = byte;
            item.pcm = {};
            item.id = next_delivery_++;
            lane.owed.push_back(item.token);
            lane.streams.back().deliveries.push_back(std::move(item));
            lane.waiting.pop_front();
        }
    }
    release_credits(now);
}

void AudioControl::release_credits(Time now) {
    auto& ledger = record().ledger;
    for (Byte role = 1; role <= 3; ++role) {
        auto& owed = flow_->lanes[role].owed;
        while (!owed.empty() && ledger.credit(role, ns(now))) {
            if (session_) phone_.credit(role, owed.front());
            owed.pop_front();
        }
    }
}

// --- The endpoint -----------------------------------------------------------

int AudioControl::descriptor() const noexcept {
    return endpoint_ && !endpoint_->closed ? endpoint_->fd.get() : -1;
}

bool AudioControl::write(Block block) {
    auto& e = *endpoint_;
    block.sequence = e.sequence + 1;
    const auto bytes = encode(block, e.expected.payload);
    if (bytes.empty()) {
        e.unwritable = true; // unreachable while the ledger and the clock agree
        return false;
    }
    const auto sent = ::send(e.fd.get(), bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent != static_cast<ssize_t>(bytes.size())) {
        // A peer that is gone shows up as EOF behind its last reports.
        e.unwritable = !(sent < 0 && (errno == EAGAIN || errno == EINTR));
        return false;
    }
    ++e.sequence;
    if (!record().ledger.sent(block, e.expected.payload)) e.unwritable = true;
    return !e.unwritable;
}

void AudioControl::send() {
    if (!live() || retiring_ || !endpoint_) return;
    auto& e = *endpoint_;
    if (!e.attached || e.closed || e.unwritable) return;
    std::array<Byte, 8192> samples;
    int budget = kRecordsPerTurn;
    for (bool more = true; more;) {
        more = false;
        for (Byte role = 1; role <= 3; ++role) {
            auto& lane = flow_->lanes[role];
            if (lane.streams.empty()) continue;
            auto& stream = lane.streams.front();
            Block block{};
            block.role = role;
            block.stream = stream.id;
            if (stream.deliveries.empty()) {
                if (!stream.end) continue;
                block.kind = audio::end;
                block.first = stream.sent;
                block.reason = stream.end;
                if (!write(block)) return;
                lane.streams.pop_front();
            } else {
                auto& item = stream.deliveries.front();
                const auto& time = item.timing;
                block.delivery = item.id;
                block.phone_us = item.phone_us;
                block.epoch = time.epoch;
                block.flags = time.epoch ? 1 : 0;
                if (!stream.started) {
                    if (!record().ledger.can_start(role)) continue;
                    block.kind = audio::start;
                    block.content = time.content;
                    if (!write(block)) return;
                    stream.started = true;
                } else {
                    const U32 size = frame_bytes(role);
                    block.kind = audio::pcm;
                    block.frames = std::min(item.frames - item.sent, e.expected.payload / size);
                    block.first = stream.sent;
                    const U32 next = item.sent + block.frames;
                    if (time.epoch) {
                        block.content = time.boundary(item.sent, item.frames);
                        block.span = static_cast<U32>(time.boundary(next, item.frames) - block.content);
                    }
                    if (next == item.frames) block.flags |= 2;
                    const std::size_t bytes = std::size_t{block.frames} * size;
                    for (std::size_t i = 0; i < bytes; ++i)
                        samples[i] = lane.memory[(lane.read + i) % lane.memory.size()];
                    block.samples = Bytes{samples}.first(bytes);
                    if (!write(block)) return;
                    lane.read += bytes;
                    item.sent = next;
                    stream.sent += block.frames;
                    if (next == item.frames) {
                        lane.marks.push_back({stream.id, stream.sent, item.arrival});
                        stream.deliveries.pop_front();
                    }
                }
            }
            more = true;
            if (--budget == 0) return;
        }
    }
}

void AudioControl::receive(Time now, int limit) {
    for (int turn = 0; turn < limit && descriptor() >= 0; ++turn) {
        auto& e = *endpoint_;
        std::array<Byte, 512> bytes;
        const auto size = ::recv(e.fd.get(), bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_TRUNC);
        if (size < 0) {
            if (errno == EAGAIN) return;
            // A peer that closed with our records unread reports ECONNRESET
            // once, ahead of its own last reports.
            if (errno == EINTR || errno == ECONNRESET) continue;
            return fail("fault", "io", now);
        }
        if (size == 0) return fail("eof", "eof", now);
        const auto record = static_cast<std::size_t>(size) > bytes.size()
                                ? std::nullopt
                                : decode(Bytes{bytes}.first(static_cast<std::size_t>(size)),
                                         e.expected.payload);
        if (!record || !e.reports.accept(*record, this->record().ledger))
            return fail("fault", "protocol", now);
        if (!e.attached) {
            if (!grants_->confirm_acquired(e.fence, now)) return fail("fault", "fenced", now);
            e.attached = true;
            set_state("flowing", "attached");
        } else if (const auto* position = std::get_if<Position>(&*record)) {
            observe(*position);
        }
    }
}

// Latency (§9) from the observed output position. A range that was lost has none.
void AudioControl::observe(const Position& p) {
    auto& marks = flow_->lanes[p.role].marks;
    const U64 reached = p.presented + p.unknown;
    const bool seen = (p.flags & 1) && p.generation == endpoint_->reports.generation();
    auto mark = std::find_if(marks.begin(), marks.end(),
                             [&](const Mark& m) { return m.stream == p.stream; });
    while (mark != marks.end() && mark->stream == p.stream && (mark->end <= reached || (p.flags & 2))) {
        if (!seen && !(p.flags & 2)) return; // the next position may say
        const U64 after = reached > mark->end ? (reached - mark->end) * 1000 * ms / rate(p.role) : 0;
        if (seen && mark->end <= reached && p.at > after && p.at - after > mark->arrival) {
            auto& worst = record().stats[p.role].latency_ns;
            worst = std::max(worst, p.at - after - mark->arrival);
        }
        mark = marks.erase(mark);
    }
}

// The endpoint ended by itself. Before ATTACH only the attempt is lost (§2.3).
// Afterwards the queue stays until a revoke.
void AudioControl::fail(std::string_view state, std::string_view cause, Time now) {
    auto& e = *endpoint_;
    if (!e.attached) {
        const auto fence = e.fence;
        const auto reason = "attach_" + std::string{cause};
        attempt_failed_ = true;
        (void)grants_->end_use(fence, now, reason);
        attempt_failed_ = false;
        endpoint_.reset();
        set_state("unattached", reason);
        return;
    }
    e.fd = {};
    e.closed = true;
    if (retiring_) record().ledger.close();
    else set_state(state, cause);
}

void AudioControl::poll(Time now) {
    if (!grants_) return;
    receive(now);
    if (endpoint_ && !endpoint_->attached && now >= endpoint_->deadline)
        fail("unattached", "timeout", now);
    admit(now);
    send();
    if (request_ && now >= request_->deadline) {
        request_.reset();
        if (live()) ++record().timeouts;
        say(kLoss, false);
    }
    flush_focus();
    watch_pressure(now);
    if (retiring_ && settled())
        if (const auto fence = grants_->pending_retire_fence(ResourceKind::audio))
            (void)grants_->report_proof(*fence, true, "", now);
    // What waited for the old endpoint belongs to the grant from here on.
    admit(now);
}

// --- Retirement (§7) --------------------------------------------------------

RetireOutcome AudioControl::begin_retire(const OperationFence&, std::string_view reason) {
    if (!flow_ || attempt_failed_) return RetireOutcome::released;
    const auto now = clock_now_();
    const bool session_only = reason == "session_ended";
    if (!session_only && !flow_->revoked) {
        flow_->revoked = true;
        request_.reset();
        waive_waiting(true);
        record().ledger.retire();
        release_credits(now);
        if (session_) say(kLoss, true);
        set_state("unattached", "revoked");
    }
    if (!retiring_) retire(session_only || !session_ ? 3 : 2, now);
    return settled() ? RetireOutcome::released : RetireOutcome::pending;
}

// Once per endpoint, whatever ends it. A second cause only changes where the
// grant goes afterwards, and the core gives it a new operation number.
void AudioControl::retire(U32 reason, Time now) {
    retiring_ = true;
    pressed_.reset();
    auto& ledger = record().ledger;
    ledger.retire();
    release_credits(now);
    if (endpoint_ && !endpoint_->attached) endpoint_.reset(); // nothing was sent
    const bool reading = descriptor() >= 0;
    if (reading) {
        for (Byte role = 1; role <= 3 && !endpoint_->unwritable; ++role) {
            auto& streams = flow_->lanes[role].streams;
            if (streams.empty() || !streams.front().started) continue;
            Block block{};
            block.kind = audio::end;
            block.role = role;
            block.stream = streams.front().id;
            block.first = streams.front().sent;
            block.reason = streams.front().deliveries.empty() && streams.front().end
                               ? streams.front().end : reason;
            (void)write(block);
        }
        (void)::shutdown(endpoint_->fd.get(), SHUT_WR);
        ledger.shutdown_write();
    } else {
        ledger.close();
    }
    for (auto& lane : flow_->lanes) {
        lane.streams.clear();
        lane.open = false;
        lane.read = lane.written = 0;
    }
}

// Both proofs (§7.1). True once, and then nothing of the old use is left.
bool AudioControl::settled() {
    if (endpoint_ && (!endpoint_->closed || !endpoint_->confirmed)) return false;
    if (flow_->revoked && focus_out_) return false;
    endpoint_.reset();
    retiring_ = false;
    for (auto& lane : flow_->lanes) lane.marks.clear();
    if (flow_->revoked) {
        flow_.reset();
    } else {
        (void)record().ledger.next_session();
        (void)record().ledger.set_window(window_);
    }
    return true;
}

core::Result<void> AudioControl::confirm_retired(
    core::ConsumerId registration, std::uint64_t incarnation, std::uint64_t grant,
    std::uint64_t session, std::string_view proof, Time now) {
    if (incarnation != grants_->incarnation()) return Error{ErrorCode::ipc_stale_incarnation};
    const auto owner = grants_->owner_of(ResourceKind::audio, grant);
    if ((proof != "drained" && proof != "cancelled") || !owner || !session || session > last_session_)
        return Error{ErrorCode::ipc_malformed_request};
    if (*owner != registration && !left_behind(grant)) return Error{ErrorCode::ipc_peer_unauthorized};
    // The caller may have seen audiod's end before we did: read up to it. The
    // limit is far above what its socket can hold.
    if (!retiring_) receive(now, 16 * kRecordsPerTurn);
    if (!endpoint_ || endpoint_->expected.grant != grant || endpoint_->expected.session != session ||
        !endpoint_->attached)
        return {}; // nothing was ever sent there, or it is already proven
    // While AA can still write to it, no statement about its output can last.
    if (!retiring_ && !endpoint_->closed) return Error{ErrorCode::ipc_stale_state};
    endpoint_->confirmed = true;
    poll(now);
    return {};
}

// --- Focus (§8) -------------------------------------------------------------

void AudioControl::say(U32 state, bool unsolicited) {
    focus_out_ = {state, unsolicited};
    flush_focus();
}

void AudioControl::flush_focus() {
    if (!focus_out_) return;
    if (!session_ || phone_.focus(focus_out_->first, focus_out_->second)) focus_out_.reset();
}

void AudioControl::phone_focus(std::uint64_t session, std::uint32_t type, Time now) {
    if (!session_ || session != session_ || type < 1 || type > 4) return;
    request_.reset();
    const U64 id = next_request_++;
    if (live()) ++record().requests;
    if (live() && type != kRelease) request_ = FocusRequest{id, now + kFocusLimit};
    else say(kLoss, false);
    emit_(AudioFocusRequested{{}, {}, {}, session_, live() ? flow_->grant : 0, id, type});
}

core::Result<void> AudioControl::reply_focus(
    core::ConsumerId caller, std::uint64_t incarnation, std::uint64_t registration,
    std::uint64_t session, std::uint64_t grant, std::uint64_t request, std::uint32_t state) {
    if (incarnation != grants_->incarnation()) return Error{ErrorCode::ipc_stale_incarnation};
    if (state < 1 || state > 7) return Error{ErrorCode::ipc_malformed_request};
    if (!live() || registration != caller.value || session != session_ || grant != flow_->grant ||
        !request_ || request != request_->id)
        return Error{ErrorCode::ipc_stale_state};
    request_.reset();
    ++record().replies;
    say(state, false);
    return {};
}

core::Result<void> AudioControl::set_focus(std::uint64_t incarnation, std::uint64_t grant,
                                           std::uint64_t session, std::uint32_t state) {
    if (incarnation != grants_->incarnation()) return Error{ErrorCode::ipc_stale_incarnation};
    if (state < 1 || state > 7) return Error{ErrorCode::ipc_malformed_request};
    if (!live() || !session_ || session != session_ || grant != flow_->grant)
        return Error{ErrorCode::ipc_stale_state};
    request_.reset();
    ++record().set;
    say(state, true);
    return {};
}

// --- Reporting --------------------------------------------------------------

void AudioControl::set_state(std::string_view state, std::string_view cause) {
    state_ = state;
    if (state_ != "pressure") pressed_.reset();
    emit_(AudioStateChanged{{}, {}, {}, session_, flow_ ? flow_->grant : 0, state_, std::string{cause}});
}

void AudioControl::watch_pressure(Time now) {
    if (!live() || retiring_ || !endpoint_ || !endpoint_->attached || endpoint_->closed) return;
    for (Byte role = 1; role <= 3; ++role) {
        if (!record().ledger.pressure(role)) continue;
        if (!pressed_) set_state("pressure", kRoles[role]);
        pressed_ = now;
        return;
    }
    // Hovering at the limit must not flood the bus.
    if (pressed_ && now - *pressed_ >= kPressureQuiet) set_state("flowing", "relieved");
}

void AudioControl::describe_resources(std::map<std::string, std::string>& out) const {
    const bool behind = endpoint_ && retiring_;
    out["audio.session"] = std::to_string(session_);
    out["audio.stream_state"] = state_;
    out["audio.retiring_grant"] = std::to_string(behind ? endpoint_->expected.grant : 0);
    out["audio.retiring_session"] = std::to_string(behind ? endpoint_->expected.session : 0);
    for (Byte role = 1; role <= 3; ++role)
        out["audio.ungranted." + std::string{kRoles[role]}] = std::to_string(ungranted_[role]);
}

void AudioControl::describe_grant(std::uint64_t grant, std::map<std::string, std::string>& out,
                                  Time now) const {
    const auto found = records_.find(grant);
    if (found == records_.end()) return;
    const auto& kept = found->second;
    std::size_t bytes = 4096; // the totals below
    for (Byte role = 1; role <= 3; ++role) {
        const auto& budget = kept.ledger.budget(role);
        const auto& total = budget.totals;
        const auto& stats = kept.stats[role];
        const auto put = [&](std::string_view key, std::string value) {
            out[std::string{kRoles[role]} + "." + std::string{key}] = std::move(value);
        };
        put("submitted", std::to_string(total.submitted));
        put("presented", std::to_string(total.presented));
        put("output_lost", std::to_string(total.output_lost));
        put("unreported", std::to_string(total.unreported));
        put("aa_cancel", std::to_string(total.aa_cancel));
        put("output_cancel", std::to_string(total.output_cancel));
        put("held", std::to_string(total.held()));
        put("withheld_ms", std::to_string(kept.ledger.withheld_ns(role, ns(now)) / ms));
        put("phone_loss", budget.withheld ? "possible" : "none");
        put("latency_max_ms", std::to_string(stats.latency_ns / ms));
        put("suspected", std::to_string(stats.suspected));
        put("suspected_ms", std::to_string(stats.suspected_ns / ms));
    }
    out["focus.requests"] = std::to_string(kept.requests);
    out["focus.replies"] = std::to_string(kept.replies);
    out["focus.set"] = std::to_string(kept.set);
    out["focus.timeouts"] = std::to_string(kept.timeouts);
    // One line per stream, the newest first if they don't all fit.
    U64 omitted = 0;
    const auto line = [&](const audio::Stream& s, std::string_view state) {
        const auto& c = s.counts;
        std::string text{kRoles[s.role]};
        text += ' ';
        text += state;
        const auto add = [&](std::string_view key, U64 value) {
            text += ' ';
            text += key;
            text += '=';
            text += std::to_string(value);
        };
        add("epoch", s.epoch);
        add("end", s.reason);
        add("submitted", c.submitted);
        add("sent", s.sent);
        add("received", s.received);
        add("presented", c.presented);
        add("output_lost", c.output_lost);
        add("unreported", c.unreported);
        add("aa_cancel", c.aa_cancel);
        add("output_cancel", c.output_cancel);
        std::string separator = " lost=";
        for (const auto& range : s.losses) {
            text += separator + std::to_string(range.first) + "+" + std::to_string(range.frames);
            separator = ",";
        }
        bytes += text.size() + 48; // key, lengths and padding
        if (bytes > kGrantBytes) ++omitted;
        else out["stream." + std::to_string(s.id)] = std::move(text);
    };
    const auto& open = kept.ledger.open();
    for (auto entry = open.rbegin(); entry != open.rend(); ++entry)
        line(entry->second, !entry->second.started ? "queued" : entry->second.ended ? "unsettled" : "open");
    const auto& recent = kept.ledger.recent();
    for (auto stream = recent.rbegin(); stream != recent.rend(); ++stream) line(*stream, "settled");
    out["streams.omitted"] = std::to_string(omitted);
}

} // namespace aa::ipc
