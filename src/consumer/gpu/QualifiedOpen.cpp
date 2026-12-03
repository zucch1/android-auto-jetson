// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/QualifiedOpen.hpp>

namespace aa::consumer::gpu {

QualifiedOpen::QualifiedOpen(std::uint64_t capture_generation, Clock::time_point opened_at,
                             std::chrono::milliseconds deadline, OpenAdmission admission)
    : capture_generation_(capture_generation), opened_at_(opened_at), deadline_(deadline), admission_(admission) {}

bool QualifiedOpen::recorded(const CaptureEvent& event) const {
    const auto found = identities_.find(event.buffer_index);
    return found != identities_.end() && found->second == event.identity;
}

std::optional<Refusal> QualifiedOpen::refuse(std::string cause) {
    if (!refusal_) {
        refusal_ = Refusal{GpuRefusal::layout_unqualified, std::move(cause)};
    }
    step_ = OpenStep::refused;
    return refusal_;
}

std::optional<Refusal> QualifiedOpen::expect(OpenStep expected) {
    if (refusal_) {
        return refusal_;
    }
    if (step_ != expected) {
        return refuse("sequence_violation");
    }
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::hold(const HeldAu& au) {
    if (auto refused = expect(OpenStep::waiting_for_entry)) {
        return refused;
    }
    // Not an entry point: the worker keeps waiting (and drops it under its
    // own counting rules). The handle is not refused for it.
    if (!au.random_access || !au.self_configuring || au.coded_width == 0 || au.coded_height == 0) {
        return Refusal{GpuRefusal::layout_unqualified, "not_entry_point"};
    }
    held_ = au;
    step_ = OpenStep::held;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::known_idr_submitted(std::uint64_t known_au_id) {
    if (auto refused = expect(OpenStep::held)) {
        return refused;
    }
    known_au_id_ = known_au_id;
    step_ = OpenStep::known_idr_submitted;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::source_change() {
    if (refusal_) {
        return refusal_;
    }
    ++source_changes_;
    if (step_ == OpenStep::known_idr_submitted && source_changes_ == 1) {
        return std::nullopt; // the only one allowed: caused by the known IDR
    }
    if (step_ == OpenStep::armed && !published_any_) {
        // The held AU itself changed the pool: this configuration cannot be
        // validated this way. The caller does not retry the same probe.
        return refuse("pool_replaced");
    }
    return refuse("source_change_after_known_idr");
}

std::optional<Refusal> QualifiedOpen::pool_allocated(const PoolCheck& check) {
    if (auto refused = expect(OpenStep::known_idr_submitted)) {
        return refused;
    }
    if (source_changes_ != 1) {
        return refuse("sequence_violation");
    }
    if (check.refusal) {
        refusal_ = check.refusal;
        step_ = OpenStep::refused;
        return refusal_;
    }
    if (check.buffers.empty()) {
        return refuse("pool_check:empty");
    }
    if (admission_ == OpenAdmission::production && check.status != EntryStatus::approved) {
        return refuse("entry_not_approved");
    }
    identities_.clear();
    for (const QualifiedBuffer& buffer : check.buffers) {
        identities_[buffer.index] = BufferIdentity{buffer.inode, buffer.allocation_size};
    }
    step_ = OpenStep::pool_recorded;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::stop_issued(std::uint32_t pre_stop_output_buffers) {
    if (auto refused = expect(OpenStep::pool_recorded)) {
        return refused;
    }
    pending_output_ = pre_stop_output_buffers;
    step_ = OpenStep::draining;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::output_returned() {
    if (auto refused = expect(OpenStep::draining)) {
        return refused;
    }
    if (pending_output_ == 0) {
        return refuse("sequence_violation");
    }
    --pending_output_;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::capture_dequeued(const CaptureEvent& event) {
    if (auto refused = expect(OpenStep::draining)) {
        return refused;
    }
    if (!recorded(event)) {
        return refuse("unrecorded_buffer");
    }
    if (event.error) {
        return refuse("known_frame_decode_error");
    }
    if (last_seen_) {
        return refuse("sequence_violation");
    }
    if (event.bytesused > 0) {
        if (known_frame_inode_) {
            return refuse("unexpected_picture");
        }
        if (event.matched_input && *event.matched_input != known_au_id_) {
            return refuse("unexpected_picture");
        }
        known_frame_inode_ = event.identity.inode;
    }
    last_seen_ = event.last;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::finish_drain() {
    if (auto refused = expect(OpenStep::draining)) {
        return refused;
    }
    if (!last_seen_ || pending_output_ != 0) {
        return refuse("sequence_violation");
    }
    if (!known_frame_inode_) {
        return refuse("known_frame_missing");
    }
    step_ = OpenStep::drained;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::known_frame_checked(bool pixels_ok) {
    if (auto refused = expect(OpenStep::drained)) {
        return refused;
    }
    if (!pixels_ok) {
        return refuse("known_frame_mismatch");
    }
    step_ = OpenStep::known_frame_checked;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::known_frame_retired() {
    if (auto refused = expect(OpenStep::known_frame_checked)) {
        return refused;
    }
    step_ = OpenStep::known_frame_retired;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::restarted(bool reqbufs_issued, const PoolIdentities& identities) {
    if (auto refused = expect(OpenStep::known_frame_retired)) {
        return refused;
    }
    if (reqbufs_issued) {
        return refuse("pool_reallocated");
    }
    if (identities != identities_) {
        return refuse("pool_identity_changed");
    }
    step_ = OpenStep::restarted;
    return std::nullopt;
}

std::optional<Refusal> QualifiedOpen::submit_held(bool headers_replace_known, Clock::time_point now) {
    if (auto refused = tick(now)) {
        return refused;
    }
    if (auto refused = expect(OpenStep::restarted)) {
        return refused;
    }
    if (!headers_replace_known) {
        return refuse("header_transition");
    }
    step_ = OpenStep::armed;
    return std::nullopt;
}

bool QualifiedOpen::may_publish(const CaptureEvent& event) {
    if (refusal_ || step_ != OpenStep::armed) {
        return false;
    }
    if (event.error || event.bytesused == 0 || !event.matched_input || *event.matched_input == known_au_id_
        || !recorded(event)) {
        return false;
    }
    published_any_ = true;
    return true;
}

std::optional<Refusal> QualifiedOpen::tick(Clock::time_point now) {
    if (refusal_) {
        return refusal_;
    }
    if (step_ != OpenStep::armed && now - opened_at_ >= deadline_) {
        return refuse("validation_timeout");
    }
    return std::nullopt;
}

} // namespace aa::consumer::gpu
