// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The packaged supervisor's projection loop (#221): one registered consumer,
// one pair of media listeners, wireless in-process and a managed wired worker.
// The loop is written against SupervisorPorts so tests can drive it without a
// phone, a helper or a real worker.

#include "WiredWorker.hpp"

#include <aa/core/Time.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/trust/Store.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace aa::wireless_receiver {

// Transport arbitration while projection is requested (#240 review P2-4).
//
// - Wired goes first when an approved phone is attached and its retry time has
//   come. Wireless runs otherwise.
// - A transport failure never ends the requested projection. A wired worker
//   that exits before `healthy_run` counts as a failed attempt for its phone and
//   backs off (`first_backoff`, doubling up to `max_backoff`). After
//   `wired_attempts` such failures in a row the phone is parked: it no longer
//   holds wireless back. A parked phone is tried again once it has been absent
//   from USB for `absent_reset` (it was unplugged and plugged in again), on a
//   new StartProjection, or on a bounded periodic re-probe every `max_backoff`
//   whenever no wireless session or bootstrap is live (a live wireless session
//   is never preempted). When wireless cannot run at all, wired keeps retrying
//   under its normal exponential backoff up to `max_backoff`.
// - A wireless run that fails backs off the same way, and wired keeps its turn.
// - While wireless waits for a phone with no session or bootstrap in progress,
//   the supervisor keeps scanning USB. An attached wired phone that is allowed
//   to run ends that wait and takes over.
struct ArbitrationPolicy final {
    std::chrono::milliseconds healthy_run{30'000};
    std::chrono::milliseconds first_backoff{1'000};
    std::chrono::milliseconds max_backoff{30'000};
    unsigned wired_attempts{3};
    std::chrono::milliseconds absent_reset{3'000};
    std::chrono::milliseconds scan_interval{250};
    // Managed wired approval (#455): an enrolment probe that has not ended by
    // then is stopped. Covers its 10 s to identify the phone and 18 s to return
    // it to phone mode (#539).
    std::chrono::milliseconds probe_timeout{30'000};
    // How long after ResumeGrants, or after a wireless selection ended, a probe
    // may start (#539). Lets a consumer that starts wireless right away do so
    // without the wait for a running probe.
    std::chrono::milliseconds probe_settle{5'000};
};

class TransportArbiter final {
public:
    using Clock = std::chrono::steady_clock;

    explicit TransportArbiter(ArbitrationPolicy policy = {}) : policy_(policy) {}

    // A new projection request: every transport gets a fresh chance.
    void reset() {
        wired_.clear();
        wireless_failures_ = 0;
        wireless_retry_ = {};
    }

    void observe_scan(const std::vector<WiredCandidate>& candidates, Clock::time_point now) {
        for (auto& [phone, state] : wired_) {
            const bool present = std::any_of(candidates.begin(), candidates.end(),
                [&](const auto& candidate) { return candidate.phone.value == phone; });
            if (present) {
                state.absent_since.reset();
            } else if (!state.absent_since) {
                state.absent_since = now;
            } else if (now - *state.absent_since >= policy_.absent_reset) {
                state = {};
                state.absent_since = now;
            }
        }
    }

    [[nodiscard]] bool wired_allowed(const WiredCandidate& candidate, Clock::time_point now,
                                     bool wireless_possible) const {
        const auto found = wired_.find(candidate.phone.value);
        if (found == wired_.end()) return true;
        const auto& state = found->second;
        if (state.failures >= policy_.wired_attempts && wireless_possible) {
            return now >= state.parked_retry;
        }
        return now >= state.retry;
    }

    void wired_started(const WiredCandidate& candidate, Clock::time_point now) {
        auto& state = wired_[candidate.phone.value];
        state.started = now;
        state.absent_since.reset();
        running_ = candidate.phone.value;
    }

    // A controlled restart (apply now, #221) ended the worker on purpose: not
    // a failed attempt, and the phone may start again at once.
    void wired_restarted(Clock::time_point now) {
        if (!running_) return;
        auto& state = wired_[*running_];
        running_.reset();
        state.retry = now;
    }

    // The worker could not be spawned: a failed attempt without a run.
    void wired_spawn_failed(const WiredCandidate& candidate, Clock::time_point now) {
        fail(wired_[candidate.phone.value], now);
    }

    void wired_exited(Clock::time_point now) {
        if (!running_) return;
        auto& state = wired_[*running_];
        running_.reset();
        if (now - state.started >= policy_.healthy_run) {
            state.failures = 0;
            state.retry = now + policy_.first_backoff;
            state.parked_retry = {};
        } else {
            fail(state, now);
        }
    }

    [[nodiscard]] bool wireless_allowed(Clock::time_point now) const { return now >= wireless_retry_; }

    void wireless_finished(bool failed, Clock::time_point now) {
        if (!failed) {
            wireless_failures_ = 0;
            return;
        }
        wireless_retry_ = now + backoff(++wireless_failures_);
    }

    [[nodiscard]] unsigned wired_failures(core::PhoneId phone) const {
        const auto found = wired_.find(phone.value);
        return found == wired_.end() ? 0U : found->second.failures;
    }
    [[nodiscard]] const ArbitrationPolicy& policy() const noexcept { return policy_; }

private:
    struct Wired final {
        unsigned failures{};
        Clock::time_point retry{};
        Clock::time_point parked_retry{};
        Clock::time_point started{};
        std::optional<Clock::time_point> absent_since{};
    };

    [[nodiscard]] std::chrono::milliseconds backoff(unsigned failures) const {
        auto delay = policy_.first_backoff;
        for (unsigned i = 1; i < failures && delay < policy_.max_backoff; ++i) delay *= 2;
        return std::min(delay, policy_.max_backoff);
    }
    void fail(Wired& state, Clock::time_point now) {
        ++state.failures;
        state.retry = now + backoff(state.failures);
        state.parked_retry = now + policy_.max_backoff;
    }

    ArbitrationPolicy policy_;
    std::map<std::uint64_t, Wired> wired_{};
    std::optional<std::uint64_t> running_{};
    unsigned wireless_failures_{};
    Clock::time_point wireless_retry_{};
};

// Whether a wireless run keeps going: the current snapshot and the phone the
// run admitted (nullopt while it waits).
using WirelessKeep =
    std::function<bool(ipc::StateSnapshot, const std::optional<trust::TransportIdentity>&)>;

struct SupervisorPorts final {
    std::function<core::Result<void>(core::Milliseconds)> cycle;
    std::function<ipc::ControlService&()> service;
    ipc::ProjectionPolicy& policy;
    std::function<const std::vector<trust::ApprovedPhone>&()> approved;
    std::function<std::vector<WiredCandidate>(const std::optional<WiredCandidate>&)> scan_wired;
    std::function<bool(const WiredCandidate&)> start_wired;
    std::function<bool()> wired_running;
    std::function<void()> stop_wired;
    std::function<void()> wired_idr;
    // Blocking wireless projection. Returns its exit status.
    std::function<int(const WirelessKeep&, const std::optional<trust::TransportIdentity>&)> run_wireless;
    // True while a wireless run waits with no session and no bootstrap.
    std::function<bool()> wireless_idle;
    std::function<void()> release_media;
    std::function<bool()> process_running;
    std::function<void(const char*, ErrorCode)> report;
    std::function<TransportArbiter::Clock::time_point()> now = TransportArbiter::Clock::now;
    std::function<void()> service_video{};
    std::function<void()> release_video{};
    std::function<void()> reap_wireless_audio{};
    // True while no phone session can start with the saved video settings
    // (#347). The supervisor then neither scans USB nor runs wireless, so an
    // impossible session is not retried and reported as a transport fault.
    std::function<bool()> video_blocked{};
    // A forced focus-transition keyframe on the wired worker (#221).
    std::function<void()> wired_keyframe{};
    // Reads what the wired worker reported (insets answers, link resets,
    // phone selections). Runs at the start of every turn and again before
    // apply now ticks (review of #356 rounds 7 to 9); returns false while
    // statuses stay queued.
    std::function<bool()> worker_status{};
    // Managed wired approval (#455). Leave all empty to turn it off.
    // USB devices on numeric ports that match no approved phone.
    std::function<std::vector<UnknownWired>()> scan_unknown_wired{};
    // Spawns the enrolment probe for one port. False: not started. It ends
    // once the phone is back in phone mode (#539). True: it only returns a phone
    // that is already in accessory mode, and refuses nobody.
    std::function<bool(const std::string&, bool)> start_probe{};
    // nullopt while the probe runs; then the identity it refused, if any.
    std::function<std::optional<std::optional<trust::WiredIdentity>>()> poll_probe{};
    std::function<void()> stop_probe{};
    // Makes `identity` the directory's wired candidate (WiredEnrolment::note_refused).
    std::function<bool(const trust::WiredIdentity&)> note_candidate{};
    // True while a stopped USB worker (wired or probe) is not confirmed gone
    // (#520): SIGKILL cannot end one the kernel holds in a USB reset. Never
    // blocks, and reaps it once it can. Empty: stopping always reaps.
    std::function<bool()> usb_worker_exiting{};
    // The identity a still running probe refused, once (#539). Empty: it is
    // reported when the probe ends.
    std::function<std::optional<trust::WiredIdentity>()> probe_candidate{};
};

// A stopped USB worker that is still exiting (#520). The supervisor keeps
// dispatching and polls it once a turn. Until it is gone:
// - no wired worker or probe starts, and USB is not scanned (the worker still
//   holds the device, and reading its descriptors would block on it);
// - standalone may run wireless, which needs nothing the worker holds;
// - managed starts nothing: the worker counts as `transport` in the release
//   summary and the receiver half of the screen's retirement is withheld,
//   because the process that had the picture is not confirmed gone.
class Supervisor final {
public:
    using Clock = TransportArbiter::Clock;

    explicit Supervisor(SupervisorPorts ports, ArbitrationPolicy policy = {})
        : ports_(std::move(ports)), arbiter_(policy) {}

    // One dispatch turn. Returns an exit status when the supervisor must end.
    std::optional<int> step(core::Milliseconds wait) {
        if (ports_.reap_wireless_audio) ports_.reap_wireless_audio();
        // Answers the worker already queued count before this turn's bus
        // calls (an ApplySettingsNow at a deadline must not expire an
        // acknowledged request; review of #356 round 9).
        if (ports_.worker_status) (void)ports_.worker_status();
        if (auto cycled = ports_.cycle(wait); !cycled) {
            ports_.report("session bus dispatch", cycled.error().code());
            return 1;
        }
        refresh_usb_exiting();
        // Both modes read the answers this turn's bus calls produced and
        // settle live settings before dispatching (review of #439 round 2).
        if (ports_.worker_status) (void)ports_.worker_status();
        if (auto* apply = ports_.service().live_apply()) apply->tick(ports_.service().viewport(), now());
        // Installation-managed requests never enter standalone arbitration.
        if (ports_.service().resource_grants()) {
            const auto result = step_managed();
            // Wireless borrows the sockets across nested bus dispatch. Only
            // release them once the run (or wired stop) has returned.
            release_stale_media();
            return result;
        }
        auto& policy = ports_.policy;
        const auto state = ports_.service().state();
        const bool wants = state.consumer.value && policy.ready &&
                           state.projection == ipc::ProjectionState::projecting;
        if (!wants) {
            restart_requested_ = false;
            ports_.stop_wired();
            if (ports_.release_video) ports_.release_video();
            wired_.reset();
            request_.reset();
            policy.active_transport.reset();
            if (!policy.ready) ports_.release_media();
            return std::nullopt;
        }
        if (request_ != state.consumer) {
            if (request_.has_value() && ports_.release_video) {
                ports_.release_video();
            }
            request_ = state.consumer;
            arbiter_.reset();
            next_scan_ = {};
        }
        if (ports_.service_video) ports_.service_video();
        const auto& approved = ports_.approved();
        if (wired_) {
            if (!approved_phone(approved, wired_->phone)) ports_.stop_wired();
            if (restart_requested_) {
                // Controlled restart (#221): end this phone session; the next
                // turn starts a new worker with the saved settings.
                restart_requested_ = false;
                ports_.stop_wired();
                arbiter_.wired_restarted(now());
                wired_.reset();
                policy.active_transport.reset();
                next_scan_ = {};
                return std::nullopt;
            }
            if (ports_.wired_running()) {
                if (ports_.service().consume_idr_recovery_request()) ports_.wired_idr();
                if (ports_.service().consume_forced_keyframe_request() && ports_.wired_keyframe) {
                    ports_.wired_keyframe();
                }
                return std::nullopt;
            }
            // The worker ended on its own (or for revocation). Projection stays
            // requested, the supervisor keeps owning the video connection (with
            // shared monotonic frame/sequence counters), and arbitration picks
            // the next transport.
            arbiter_.wired_exited(now());
            wired_.reset();
            policy.active_transport.reset();
            return std::nullopt;
        }

        if (ports_.video_blocked && ports_.video_blocked()) return std::nullopt;
        if (start_wired_if_allowed(approved)) return std::nullopt;

        if (policy.wireless && arbiter_.wireless_allowed(now()) && has_wireless(approved)) {
            policy.active_transport = ipc::ProjectionTransport::wireless;
            const auto consumer = state.consumer;
            const auto result = ports_.run_wireless(
                [this, consumer](ipc::StateSnapshot current,
                                 const std::optional<trust::TransportIdentity>& admitted) {
                    return keep_wireless(consumer, current, admitted);
                }, std::nullopt);
            policy.active_transport.reset();
            arbiter_.wireless_finished(result != 0, now());
            const auto after = ports_.service().state();
            const bool wants_after = after.consumer.value && policy.ready &&
                                     after.projection == ipc::ProjectionState::projecting;
            if (!wants_after) {
                if (ports_.release_video) ports_.release_video();
                request_.reset();
            }
            if (!policy.ready) ports_.release_media();
            if (result != 0 && !ports_.process_running()) return result;
        }
        return std::nullopt;
    }

    // Apply now (#221): end the running phone session so a new one starts
    // with the saved settings, keeping the projection requested and, in
    // managed mode, the StartSession selection. False when no transport is
    // running.
    [[nodiscard]] bool request_restart() {
        if (!ports_.policy.active_transport) return false;
        restart_requested_ = true;
        return true;
    }

    [[nodiscard]] const TransportArbiter& arbiter() const noexcept { return arbiter_; }
    [[nodiscard]] const std::optional<WiredCandidate>& wired() const noexcept { return wired_; }

    // Managed wired approval (#455): what the supervisor tracks per USB port
    // whose device matches no approved phone. Exposed for tests.
    enum class ApprovalPhase { probing, no_candidate, candidate, prompting, settled };
    [[nodiscard]] std::optional<ApprovalPhase> approval_phase(const std::string& port) const {
        const auto found = watched_.find(port);
        if (found == watched_.end()) return std::nullopt;
        return found->second.phase;
    }

    // Ends a running probe (the supervisor is stopping).
    void stop_approval() { end_probe(); }

private:
    // The one place that asks the port, so every decision in a turn agrees.
    void refresh_usb_exiting() {
        const bool exiting = ports_.usb_worker_exiting && ports_.usb_worker_exiting();
        if (exiting && !usb_exiting_) ports_.report("USB worker still exiting after SIGKILL", ErrorCode::timeout);
        if (exiting != usb_exiting_) next_scan_ = {};  // the last scan is old by now
        usb_exiting_ = exiting;
        if (!exiting && worker_retiring_) {
            worker_retiring_ = false;
            ports_.service().report_screen_receiver_retired();
        }
        // Counts as transport in the release summary until it is reaped.
        ports_.service().set_usb_worker_active(probing_.has_value() || usb_exiting_);
    }

    [[nodiscard]] bool approval_fenced() {
        auto& service = ports_.service();
        const auto* grants = service.resource_grants();
        return !grants || grants->barrier_raised() || !service.registered_consumer().value;
    }

    void scan_managed_usb() {
        refresh_usb_exiting();
        if (usb_exiting_) {
            if (approval_fenced()) end_probe();
            return;
        }
        const auto time = now();
        if (time < next_scan_) return;
        next_scan_ = time + arbiter_.policy().scan_interval;
        attached_ = ports_.scan_wired(std::nullopt);
        std::vector<core::PhoneId> phones;
        for (const auto& candidate : attached_) phones.push_back(candidate.phone);
        ports_.service().observe_phones(ipc::ProjectionTransport::wired, std::move(phones));
        tick_approval(time);
    }

    [[nodiscard]] bool wireless_selected() {
        const auto selected = ports_.service().selected_session();
        return selected && selected->transport == ipc::ProjectionTransport::wireless;
    }

    // #539: the phone keeps the car session a probe makes it open until it
    // leaves accessory mode, and then drops the next Wi-Fi session with it.
    // A probe ends only once the phone has left. So wireless waits for the
    // probe that runs, and until a phone found in accessory mode is returned.
    [[nodiscard]] bool wireless_waits_for_probe() const {
        return probing_ || (leftover_ && !usb_exiting_);
    }

    struct Watched final {
        ApprovalPhase phase{ApprovalPhase::probing};
        // Device fingerprints that count as this same attachment: the one the
        // probe saw, then the phone's native and accessory-mode descriptors.
        std::vector<std::string> fingerprints{};
        std::optional<trust::WiredIdentity> identity{};
        core::PairingRequestId request{};
        core::ConsumerId consumer{};
        std::optional<Clock::time_point> absent_since{};
        // A probe or a return ran its course: the phone is not returned again.
        bool returned{};
    };

    // Managed wired approval (#455). A never-approved USB phone reaches the
    // registered consumer as a receiver-opened pairing request; nothing here
    // approves, selects or starts anything.
    //   1. A device that matches no approved phone gets one enrolment probe
    //      (one at a time, only while a consumer is registered). The probe
    //      worker switches it to accessory mode and reports the identity
    //      admission refused; no session, picture or sound.
    //   2. The identity becomes the directory's candidate and the consumer
    //      gets PairingRequest (ControlService::open_wired_prompt).
    //   3. Any answer, or no answer before the request expires, settles the
    //      attachment: no further prompt until the device has been absent for
    //      `absent_reset` (unplugged). "Yes" approves through the usual durable
    //      ConfirmPhonePairing; the next scan then lists the phone as attached
    //      with its approved phone_id, ready for StartSession.
    //   4. A request closed because the consumer went away is not an answer:
    //      the next registered consumer is asked again.
    //   5. Nothing probes between ReleaseAll (or registration loss, which raises
    //      the barrier too) and ResumeGrants. A running probe is stopped at
    //      once and its attachment forgotten, so it is probed again
    //      after ResumeGrants; until it has been reaped it counts as transport
    //      in the release summary. A prompt already open stays open: it holds
    //      no device, and a yes only writes the approval, which StartSession
    //      cannot use before ResumeGrants. No new prompt opens meanwhile.
    //   6. No probe starts while a wireless session is selected or running, or
    //      for `probe_settle` after that or after ResumeGrants (#539).
    //   7. An unknown phone found in accessory mode, left there by a probe that
    //      was cut short or by an earlier run, is first returned to phone mode,
    //      also ahead of a selected wireless session that has not started. Once
    //      back it is a new device to 1 to 6, unless it was already asked about.
    void end_probe() {
        if (!probing_) return;
        if (ports_.stop_probe) ports_.stop_probe();
        if (ports_.poll_probe) (void)ports_.poll_probe();
        leftover_ = true;  // until a scan shows otherwise
        if (watched_[*probing_].phase == ApprovalPhase::probing) watched_.erase(*probing_);
        probing_.reset();
        refresh_usb_exiting();
    }

    void tick_approval(Clock::time_point time) {
        if (!ports_.scan_unknown_wired || !ports_.start_probe || !ports_.poll_probe ||
            !ports_.note_candidate) {
            return;
        }
        auto& service = ports_.service();
        const bool fenced = approval_fenced();
        if (fenced) end_probe();
        const bool wireless = wireless_selected();
        if (fenced || wireless) probe_after_ = time + arbiter_.policy().probe_settle;
        if (usb_exiting_) return;
        const auto unknown = ports_.scan_unknown_wired();
        if (probing_) {
            auto& entry = watched_[*probing_];
            const auto refused = [&](const std::optional<trust::WiredIdentity>& candidate) {
                if (entry.phase != ApprovalPhase::probing || !candidate ||
                    candidate->port_context != *probing_ || !trust::validated_wired_phone_key(*candidate)) {
                    return;
                }
                entry.identity = *candidate;
                entry.phase = ApprovalPhase::candidate;
                entry.fingerprints.push_back(usb_fingerprint(candidate->usb_vendor_id,
                                                             candidate->usb_product_id,
                                                             candidate->usb_serial));
                for (const auto* product : {"2d00", "2d01"}) {
                    entry.fingerprints.push_back(usb_fingerprint("18d1", product, candidate->aoa_serial));
                }
            };
            // Ask the consumer while the probe still returns the phone (#539).
            if (ports_.probe_candidate) refused(ports_.probe_candidate());
            auto polled = ports_.poll_probe();
            if (!polled && time - probe_started_ >= arbiter_.policy().probe_timeout) {
                if (ports_.stop_probe) ports_.stop_probe();
                polled = ports_.poll_probe();
                if (!polled) polled = std::optional<trust::WiredIdentity>{};
            }
            if (polled) {
                refused(*polled);
                if (entry.phase == ApprovalPhase::probing) entry.phase = ApprovalPhase::no_candidate;
                entry.returned = true;
                entry.absent_since.reset();
                probing_.reset();
                refresh_usb_exiting();
            }
        }
        // Presence: an attachment ends once its port has held none of its
        // devices for absent_reset (the probe's own re-enumeration is shorter).
        for (auto it = watched_.begin(); it != watched_.end();) {
            auto& entry = it->second;
            const bool present = probing_ == it->first ||
                std::any_of(unknown.begin(), unknown.end(), [&](const auto& device) {
                    return device.port == it->first &&
                           std::find(entry.fingerprints.begin(), entry.fingerprints.end(),
                                     device.fingerprint) != entry.fingerprints.end();
                });
            if (present) {
                entry.absent_since.reset();
            } else if (!entry.absent_since) {
                entry.absent_since = time;
            } else if (time - *entry.absent_since >= arbiter_.policy().absent_reset) {
                if (entry.phase == ApprovalPhase::prompting) service.close_wired_prompt(entry.request);
                it = watched_.erase(it);
                continue;
            }
            ++it;
        }
        const auto consumer = service.registered_consumer();
        for (auto& [port, entry] : watched_) {
            if (entry.phase == ApprovalPhase::prompting) {
                const auto outcome = service.recorded_pairing_outcome(entry.request);
                if (outcome && *outcome == "pending") continue;
                // Closed by consumer loss, not by an answer: ask the next consumer.
                entry.phase = outcome && *outcome == "cancelled" && consumer != entry.consumer
                                  ? ApprovalPhase::candidate
                                  : ApprovalPhase::settled;
            }
            if (entry.phase == ApprovalPhase::candidate && !fenced && !entry.absent_since &&
                ports_.note_candidate(*entry.identity)) {
                if (const auto request = service.open_wired_prompt()) {
                    entry.phase = ApprovalPhase::prompting;
                    entry.request = request.value();
                    entry.consumer = consumer;
                }
            }
        }
        const auto leftover = std::find_if(unknown.begin(), unknown.end(), [&](const auto& device) {
            const auto found = watched_.find(device.port);
            return accessory_mode(device) && (found == watched_.end() || !found->second.returned);
        });
        leftover_ = leftover != unknown.end();
        if (probing_ || usb_exiting_ || fenced ||
            ports_.policy.active_transport == ipc::ProjectionTransport::wireless) {
            return;
        }
        if (leftover_) {
            start_probe(*leftover, true, time);
            return;
        }
        if (wireless || (ports_.policy.wireless && time < probe_after_)) return;
        for (const auto& device : unknown) {
            if (watched_.contains(device.port)) continue;
            start_probe(device, false, time);
            break;
        }
    }

    static bool accessory_mode(const UnknownWired& device) {
        return device.fingerprint.starts_with("18d1:2d00:") || device.fingerprint.starts_with("18d1:2d01:");
    }

    // Keeps what is known about the attachment, if anything.
    void start_probe(const UnknownWired& device, bool return_only, Clock::time_point time) {
        auto& service = ports_.service();
        const auto [found, added] = watched_.try_emplace(device.port);
        auto& entry = found->second;
        if (added) {
            entry.fingerprints.push_back(device.fingerprint);
            if (return_only) entry.phase = ApprovalPhase::no_candidate;
        }
        // Counted before the spawn, so no release in between misses it.
        service.set_usb_worker_active(true);
        if (ports_.start_probe(device.port, return_only)) {
            probing_ = device.port;
            probe_started_ = time;
            return;
        }
        if (added) entry.phase = ApprovalPhase::no_candidate;
        entry.returned = true;
        service.set_usb_worker_active(false);
        ports_.report("wired enrolment probe", ErrorCode::transport_unavailable);
    }

    void release_stale_media() {
        if (!wired_ && media_selection_ && media_selection_ != ports_.service().selected_session()) {
            ports_.release_media();
            media_selection_.reset();
        }
    }

    // A controlled restart (#495) ends the run like any other, with the same
    // screen, Wi-Fi and Bluetooth retirement, but keeps the selection and its
    // projection. The next turns then start that selection through the checks
    // every new StartSession passes, so a revoke, a barrier, a new selection or
    // a forgotten phone during the restart wins. The request belongs to the
    // current run: each run starts without one. A replacement run that fails or
    // ends is not retried.
    std::optional<int> step_managed() {
        auto& service = ports_.service();
        auto& active = ports_.policy.active_transport;
        scan_managed_usb();
        const auto selected = service.selected_session();
        // A waiting request can be replaced between turns. Never pass its
        // queued connections to a new selection, even for the same phone.
        release_stale_media();
        if (selected && !media_selection_ && !worker_retiring_) {
            if (auto opened = ports_.policy.check_ready(); !opened) {
                service.end_session(*selected);
                ports_.report("managed projection media", opened.error().code());
                return std::nullopt;
            }
            media_selection_ = selected;
            if (service.selected_session() != selected) return std::nullopt;
        }
        if (media_selection_ && media_selection_ == selected && ports_.service_video) ports_.service_video();
        const auto& approved = ports_.approved();
        if (wired_) {
            bool restart = false;
            if (selected != media_selection_ || !approved_phone(approved, wired_->phone)) {
                ports_.stop_wired();
            } else if (ports_.wired_running()) {
                if (!restart_requested_) {
                    if (service.consume_idr_recovery_request()) ports_.wired_idr();
                    if (service.consume_forced_keyframe_request() && ports_.wired_keyframe) {
                        ports_.wired_keyframe();
                    }
                    return std::nullopt;
                }
                restart = true;
                ports_.stop_wired();
                next_scan_ = {};  // the phone may have re-enumerated
            }
            refresh_usb_exiting();
            worker_retiring_ = usb_exiting_;
            service.on_screen_session_ended();
            if (!worker_retiring_) service.report_screen_receiver_retired();
            // Close the old video connection before the next bus call: a
            // ConfirmScreenRetired there would finish the retirement and leave
            // nothing that tells the video owner to close it.
            if (ports_.service_video) ports_.service_video();
            if (!restart) service.end_session(*media_selection_);
            wired_.reset();
            active.reset();
            return std::nullopt;
        }
        if (!selected) {
            if (service.screen_retiring_attachment() != 0 && !worker_retiring_) {
                service.report_screen_receiver_retired();
            }
            return std::nullopt;
        }
        const auto entry = std::find_if(approved.begin(), approved.end(), [&](const auto& row) {
            return row.phone_id == selected->phone;
        });
        if (entry == approved.end()) {
            service.end_session(*selected);
            return std::nullopt;
        }
        // The selection stays queued until the old worker is confirmed gone.
        if (worker_retiring_) return std::nullopt;
        if (selected->transport == ipc::ProjectionTransport::wired) {
            if (usb_exiting_) return std::nullopt;
            const auto candidate = std::find_if(attached_.begin(), attached_.end(), [&](const auto& row) {
                return row.phone == selected->phone;
            });
            if (candidate == attached_.end()) return std::nullopt;
            if (!ports_.start_wired(*candidate)) {
                service.end_session(*selected);
                ports_.report("wired projection worker", ErrorCode::transport_unavailable);
                return std::nullopt;
            }
            restart_requested_ = false;
            wired_ = *candidate;
            active = selected->transport;
            return std::nullopt;
        }

        // A replacement selection can arrive while the previous wireless
        // transport is unwinding. Leave it queued until AP and Bluetooth proofs arrive.
        if (service.resource_grants()->pending_retire_fence(ipc::ResourceKind::wifi) ||
            service.resource_grants()->pending_retire_fence(ipc::ResourceKind::bluetooth))
            return std::nullopt;
        if (wireless_waits_for_probe()) return std::nullopt;
        // Copy before dispatching bus calls that can invalidate the store.
        const auto identity = entry->identity;
        if (!std::holds_alternative<trust::WirelessIdentity>(identity)) {
            service.end_session(*selected);
            return std::nullopt;
        }
        const auto key = trust::identity_key(identity);
        bool observed = false;
        bool restart = false;
        restart_requested_ = false;
        active = selected->transport;
        const auto result = ports_.run_wireless(
            [&](ipc::StateSnapshot, const std::optional<trust::TransportIdentity>& admitted) {
                if (service.selected_session() != selected) return false;
                scan_managed_usb();
                const auto& current = ports_.approved();
                const bool still_approved = std::any_of(current.begin(), current.end(), [&](const auto& row) {
                    return row.phone_id == selected->phone && trust::identity_key(row.identity) == key;
                });
                if (!still_approved || (admitted && trust::identity_key(*admitted) != key)) return false;
                if (restart_requested_) {
                    restart = true;
                    return false;
                }
                if (observed != admitted.has_value()) {
                    observed = admitted.has_value();
                    if (observed) service.observe_phones(selected->transport, {selected->phone});
                    else service.observe_phones(selected->transport, {});
                }
                return true;
            }, identity);
        service.observe_phones(selected->transport, {});
        active.reset();
        // A run that failed while it unwound is an ordinary end, not a restart.
        if (!restart || result != 0) service.end_session(*selected);
        if (result != 0 && !ports_.process_running()) return result;
        return std::nullopt;
    }

    [[nodiscard]] Clock::time_point now() const {
        return ports_.now ? ports_.now() : Clock::now();
    }
    static bool approved_phone(const std::vector<trust::ApprovedPhone>& approved, core::PhoneId phone) {
        return std::any_of(approved.begin(), approved.end(),
                           [&](const auto& entry) { return entry.phone_id == phone; });
    }
    static bool has_wireless(const std::vector<trust::ApprovedPhone>& approved) {
        return std::any_of(approved.begin(), approved.end(), [](const auto& entry) {
            return std::holds_alternative<trust::WirelessIdentity>(entry.identity);
        });
    }
    static bool approves(const std::vector<trust::ApprovedPhone>& approved,
                         const trust::TransportIdentity& identity) {
        const auto key = trust::identity_key(identity);
        return std::any_of(approved.begin(), approved.end(), [&](const auto& entry) {
            return trust::identity_key(entry.identity) == key;
        });
    }
    [[nodiscard]] bool wireless_possible(const std::vector<trust::ApprovedPhone>& approved) const {
        return ports_.policy.wireless && has_wireless(approved);
    }

    // Scans at most every scan_interval. Returns the allowed candidate, if any.
    std::optional<WiredCandidate> allowed_candidate(const std::vector<trust::ApprovedPhone>& approved) {
        refresh_usb_exiting();
        if (usb_exiting_) return std::nullopt;
        const auto current_time = now();
        if (!ports_.policy.wired || current_time < next_scan_) return std::nullopt;
        next_scan_ = current_time + arbiter_.policy().scan_interval;
        const auto candidates = ports_.scan_wired(last_wired_);
        arbiter_.observe_scan(candidates, current_time);
        const bool fallback = wireless_possible(approved);
        for (const auto& candidate : candidates) {
            if (arbiter_.wired_allowed(candidate, current_time, fallback)) return candidate;
        }
        return std::nullopt;
    }

    bool start_wired_if_allowed(const std::vector<trust::ApprovedPhone>& approved) {
        const auto candidate = allowed_candidate(approved);
        if (!candidate) return false;
        const auto current_time = now();
        if (!ports_.start_wired(*candidate)) {
            // Backoff limits the retry rate and with it this report.
            arbiter_.wired_spawn_failed(*candidate, current_time);
            ports_.report("wired projection worker", ErrorCode::transport_unavailable);
            return false;
        }
        wired_ = candidate;
        last_wired_ = candidate;
        arbiter_.wired_started(*candidate, current_time);
        ports_.policy.active_transport = ipc::ProjectionTransport::wired;
        return true;
    }

    bool keep_wireless(core::ConsumerId consumer, ipc::StateSnapshot current,
                       const std::optional<trust::TransportIdentity>& admitted) {
        const auto& policy = ports_.policy;
        const auto& approved = ports_.approved();
        if (restart_requested_) {
            restart_requested_ = false;
            return false;
        }
        if (!policy.ready || !policy.wireless || current.consumer != consumer ||
            current.projection != ipc::ProjectionState::projecting || !has_wireless(approved) ||
            (admitted && !approves(approved, *admitted))) {
            return false;
        }
        // A phone plugged in while wireless waits takes over.
        if (ports_.wireless_idle() && allowed_candidate(approved)) {
            next_scan_ = {};
            return false;
        }
        return true;
    }

    SupervisorPorts ports_;
    TransportArbiter arbiter_;
    std::optional<core::ConsumerId> request_{};
    std::optional<WiredCandidate> wired_{};
    std::optional<ipc::SessionSelection> media_selection_{};
    std::vector<WiredCandidate> attached_{};
    std::optional<WiredCandidate> last_wired_{};
    Clock::time_point next_scan_{};
    bool restart_requested_{};
    std::map<std::string, Watched> watched_{};
    std::optional<std::string> probing_{};
    Clock::time_point probe_started_{};
    Clock::time_point probe_after_{};
    // As of the last scan: an unknown phone is in accessory mode and nothing
    // has tried to return it yet (#539).
    bool leftover_{};
    // As of the last refresh_usb_exiting().
    bool usb_exiting_{};
    // Managed: the worker that had the picture is the one still exiting.
    bool worker_retiring_{};
};

} // namespace aa::wireless_receiver
