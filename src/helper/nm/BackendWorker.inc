// SPDX-License-Identifier: GPL-3.0-or-later
    void run() {
        std::uint64_t attempted = 0;
        std::uint64_t observed_generation = 0;
        // Commands and D-Bus calls for a held AP run on these two clocks, not on every sweep (#481).
        constexpr auto health_period = std::chrono::milliseconds(500);
        auto next_regulatory = Clock::now();
        auto next_health = Clock::now();
        auto next_revoke = Clock::now();
        for (;;) {
            std::shared_ptr<BaselineJob> baseline;
            bool request{}, quit{}, revoke{}, pending_revocation{};
            std::uint64_t epoch{};
            { std::unique_lock lock{mutex};
              changed.wait_for(lock, std::chrono::milliseconds(100), [this, observed_generation, next_revoke] {
                  return exiting || (baseline_job && !baseline_job->claimed) || snapshot_job || fence_job ||
                      generation != observed_generation ||
                      (revoke_pending && Clock::now() >= next_revoke);
              });
              if (baseline_job && !baseline_job->claimed) {
                  baseline = baseline_job;
                  baseline->claimed = true;
              }
              request = wanted; quit = exiting; epoch = generation; observed_generation = epoch;
              pending_revocation = revoke_pending;
              revoke = pending_revocation && Clock::now() >= next_revoke;
            }
            auto finish_baseline = [&](BaselineSample sample) {
                if (!baseline) return;
                std::shared_ptr<BaselineJob> dropped;
                {
                    const std::lock_guard lock{mutex};
                    baseline->value = sample.value;
                    baseline->probe = std::move(sample.probe);
                    baseline->completed_at = Clock::now();
                    if (baseline_job == baseline &&
                        (sample.value == ApBaseline::pending || generation != baseline->epoch || wanted || exiting || revoke_pending)) {
                        dropped = std::move(baseline_job);
                    }
                    changed.notify_all();
                }
            };
            if (quit) { finish_baseline({ApBaseline::pending, {}}); (void)stop(); return; }
            std::shared_ptr<SnapshotJob> job;
            { const std::lock_guard lock{mutex}; job = std::move(snapshot_job); }
            if (job) {
                core::Result<ApSnapshot> result{Error{ErrorCode::helper_unavailable}};
                if (!job->deadline.expired() && current(epoch) && activation.generation == epoch &&
                    !activation.password.empty() && connection && actual_channel(policy, *commands)) {
                    connection->collection_deadline(job->deadline);
                    const auto first = connection->endpoint(policy, device);
                    const auto second = connection->endpoint(policy, device);
                    if (first && second && first.value() == second.value() && actual_channel(policy, *commands) &&
                        current(epoch) && !job->deadline.expired()) {
                        auto snapshot = activation;
                        snapshot.bssid = first.value().first; snapshot.ip = first.value().second;
                        const std::lock_guard lock{mutex};
                        if (generation == epoch && wanted && !exiting && !revoke_pending && state == State::active) {
                            result = snapshot;
                            validated_epoch = epoch; validated_endpoint = first.value(); validated_deadline = job->authority_deadline;
                        }
                    }
                    if (!result && !connection->identity_current(policy, device)) {
                        std::shared_ptr<BaselineJob> dropped;
                        const std::lock_guard lock{mutex};
                        validated_epoch = 0;
                        if (generation == epoch) { ++generation; dropped = std::move(baseline_job); wanted = false; state = State::unavailable; }
                    }
                    connection->collection_deadline({});
                }
                // A failed collection may mean a lost AP: check below, in this same pass.
                if (!result) next_health = Clock::now();
                job->result.set_value(std::move(result));
            }
            std::shared_ptr<FenceJob> fence;
            { const std::lock_guard lock{mutex}; fence = std::move(fence_job); }
            if (fence) {
                bool sent{};
                connection->collection_deadline(fence->deadline);
                const auto endpoint = !fence->deadline.expired() && current(fence->epoch) ?
                    connection->endpoint(policy, device) : core::Result<std::pair<std::string, std::string>>{Error{ErrorCode::helper_unavailable}};
                const bool channel_current = endpoint && actual_channel(policy, *commands);
                {
                    std::shared_ptr<BaselineJob> dropped;
                    const std::lock_guard lock{mutex};
                    if (channel_current && endpoint.value() == validated_endpoint && validated_epoch == fence->epoch &&
                        generation == fence->epoch && wanted && !exiting && !revoke_pending && state == State::active &&
                        !fence->deadline.expired()) {
                        fence->send(); sent = true;
                    } else {
                        validated_epoch = 0;
                        if (generation == fence->epoch) { ++generation; dropped = std::move(baseline_job); wanted = false; state = State::unavailable; }
                    }
                }
                connection->collection_deadline({});
                // The fence has just made every periodic check except the regulatory one.
                if (sent) next_health = Clock::now() + health_period;
                fence->result.set_value(sent);
            }
            if (baseline && (request || pending_revocation)) finish_baseline({ApBaseline::pending, {}});
            if (pending_revocation && !revoke) continue;
            if (revoke) {
                if (protected_interface && !quarantined && !table_unsettled) quarantined = quarantine_input();
                if (!rotated) rotated = credentials(policy, true).has_value();
                const bool safe = stop();
                const std::lock_guard lock{mutex};
                state = safe && rotated ? State::inactive : State::unavailable;
                if (safe && rotated) { revoke_pending = false; revoke_done = true; changed.notify_all(); }
                next_revoke = Clock::now() + std::chrono::milliseconds(100);
                continue;
            }
            if (!request) {
                attempted = epoch;
                const bool had_protected = protected_interface;
                const bool stopped = !had_protected || stop();
                if (had_protected && stopped && !baseline) {
                    std::shared_ptr<BaselineJob> dropped;
                    const std::lock_guard lock{mutex};
                    if (baseline_job && baseline_job->value.has_value()) dropped = std::move(baseline_job);
                }
                publish(stopped ? State::inactive : State::unavailable);
                if (baseline) finish_baseline(inspect_baseline());
                continue;
            }
            if (attempted != epoch) {
                bool restart{};
                { const std::lock_guard lock{mutex}; restart = rekey_pending; }
                // Deactivation can acknowledge before the device is actually
                // inactive. Keep the restart pending until shutdown is proved.
                if (restart && !stop()) { publish(State::unavailable); continue; }
                attempted = epoch;
                { const std::lock_guard lock{mutex}; if (generation == epoch) rekey_pending = false; }
                if (!start(epoch)) {
                    (void)stop();
                    publish(State::unavailable);
                    std::cerr << "system-helper: AP startup failed; check jurisdiction, ap.conf channel, NM and isolation\n";
                }
                continue;
            }
            State observed;
            { const std::lock_guard lock{mutex}; observed = state; }
            const bool regulatory_due = Clock::now() >= next_regulatory;
            if (observed == State::active && !regulatory_due && Clock::now() < next_health) continue;
            bool regulatory_ok = true;
            if (observed == State::active) {
                next_health = Clock::now() + health_period;
                if (regulatory_due) {
                    regulatory_ok = eligible(policy, *commands);
                    next_regulatory = Clock::now() + std::chrono::seconds(1);
                }
            }
            if (observed == State::active && (!regulatory_ok || !connection->healthy() || !connection->active() ||
                !actual_channel(policy, *commands))) {
                publish(State::unavailable); (void)stop();
                std::cerr << "system-helper: AP lost eligibility/channel/owner; rolled back\n";
            } else if (observed == State::unavailable && protected_interface) (void)stop();
        }
    }
