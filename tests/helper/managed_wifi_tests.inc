// SPDX-License-Identifier: GPL-3.0-or-later
// Runs only against the private NM, BlueZ and firewall fixtures.
TEST_F(NmDaemon, ManagedWifiRequiresCleanBaselineAndFreshBootstrapAfterRevoke) {
    start();
    using ipc::ResourceKind;
    using ipc::ResourceState;
    constexpr auto wifi = ResourceKind::wifi;
    const core::ConsumerId owner{17};
    wireless_receiver::ManagedWifi backend{*client};
    ipc::ResourceGrantCore grants{42, &backend};
    const auto wait = [&](ResourceState state) {
        return eventually([&] { backend.poll(grants); return grants.state_of(wifi) == state; });
    };
    const auto grant = [&] { return grants.grant_resource(owner, 42, "wifi", 0, 0, {}, Clock::now()); };
    ASSERT_TRUE(grants.resume_grants(42, 1, Clock::now()));
    boundary->table = true;
    ASSERT_TRUE(eventually([&] {
        backend.poll(grants);
        return grants.get_resources(owner, Clock::now()).at("wifi.reason") == "quarantine";
    }));
    EXPECT_FALSE(grant());
    EXPECT_EQ(boundary->removals, 0);
    EXPECT_EQ(nm->starts, 0);
    boundary->table = false;
    ASSERT_TRUE(wait(ResourceState::idle));
    EXPECT_FALSE(backend.begin(grants, owner));

    // Establish a bond in the private adapter before the two named reconnects.
    acquire();
    ASSERT_TRUE(state(State::active));
    client->teardown(core::ConsumerId{1});
    ASSERT_TRUE(state(State::inactive));
    const trust::TransportIdentity identity{trust::WirelessIdentity{"02:00:00:00:00:01", "02:00:00:00:00:AA"}};
    ASSERT_TRUE(store->approve(identity));
    ASSERT_EQ(bluez.command("paired"), "ok");
    std::optional<ApSnapshot> old;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto number = grant();
        ASSERT_TRUE(number);
        EXPECT_FALSE(backend.begin(grants, core::ConsumerId{18}));
        ASSERT_TRUE(client->reconnect(identity));
        const auto source = backend.begin(grants, owner);
        ASSERT_TRUE(source);
        ASSERT_TRUE(client->acquire_ap(source.value()));
        EXPECT_EQ(grants.state_of(wifi), ResourceState::acquiring);
        ASSERT_TRUE(state(State::active));
        ASSERT_TRUE(backend.activated(grants));
        EXPECT_EQ(grants.state_of(wifi), ResourceState::active);
        ASSERT_EQ(bluez.command("NewConnection"), "allowed");
        HandoffFailure failure{};
        const auto peer = client->poll_bootstrap(source.value(), failure);
        ASSERT_TRUE(peer);
        const auto snapshot = client->get_ap_credentials(source.value(), peer.value().handle);
        ASSERT_TRUE(snapshot);
        EXPECT_EQ(client->ap_baseline().value(), ApBaseline::pending);
        if (old) {
            EXPECT_NE(old->generation, snapshot.value().generation);
            EXPECT_FALSE(old->password == snapshot.value().password);
            EXPECT_NE(old->ssid, snapshot.value().ssid);
            backend.stopped(grants);
            ASSERT_TRUE(wait(ResourceState::granted));
            EXPECT_FALSE(boundary->table);
            break;
        }
        old = snapshot.value();
        boundary->block_remove = true;
        ASSERT_TRUE(grants.revoke_resource(owner, 42, "wifi", number.value(), 5000, "user", Clock::now()));
        EXPECT_EQ(grants.state_of(wifi), ResourceState::revoking);
        EXPECT_FALSE(grants.permits_session(wifi, owner));
        EXPECT_FALSE(grant());
        backend.stopped(grants);
        ASSERT_TRUE(wait(ResourceState::unproven));
        EXPECT_EQ(grants.get_resources(owner, Clock::now()).at("wifi.reason"), "quarantine");
        EXPECT_FALSE(client->get_ap_credentials(source.value(), peer.value().handle));
        EXPECT_FALSE(grant());
        boundary->block_remove = false;
        ASSERT_TRUE(wait(ResourceState::idle));
        EXPECT_FALSE(nm->active_now);
        EXPECT_FALSE(boundary->table);
        const auto released = grants.get_grant(owner, 42, "wifi", number.value(), Clock::now());
        ASSERT_TRUE(released);
        EXPECT_EQ(released.value().at("state"), "released");
    }
}

TEST_F(NmDaemon, ManagedWifiRevokedDuringActivationCannotResurrect) {
    start();
    constexpr auto wifi = ipc::ResourceKind::wifi;
    const core::ConsumerId owner{19};
    wireless_receiver::ManagedWifi backend{*client};
    ipc::ResourceGrantCore grants{43, &backend};
    ASSERT_TRUE(grants.resume_grants(43, 1, Clock::now()));
    ASSERT_TRUE(eventually([&] { backend.poll(grants); return grants.state_of(wifi) == ipc::ResourceState::idle; }));
    const auto number = grants.grant_resource(owner, 43, "wifi", 0, 0, {}, Clock::now());
    ASSERT_TRUE(number);
    nm->stall = true;
    const auto source = backend.begin(grants, owner);
    ASSERT_TRUE(source);
    ASSERT_TRUE(client->acquire_ap(source.value()));
    ASSERT_TRUE(eventually([&] { return nm->starts == 1; }));
    ASSERT_TRUE(grants.release_all(owner, 43, 0, "sleep", Clock::now()));
    EXPECT_FALSE(backend.activated(grants));
    EXPECT_EQ(grants.state_of(wifi), ipc::ResourceState::unproven);
    backend.stopped(grants);
    ASSERT_TRUE(eventually([&] { backend.poll(grants); return grants.state_of(wifi) == ipc::ResourceState::idle; }));
    EXPECT_FALSE(nm->active_now);
    EXPECT_FALSE(boundary->table);
    EXPECT_TRUE(grants.barrier_raised());
}

TEST_F(NmDaemon, ManagedWifiBusyReturnsToGrantOnlyAfterProof) {
    start();
    constexpr auto wifi = ipc::ResourceKind::wifi;
    const core::ConsumerId owner{23};
    wireless_receiver::ManagedWifi backend{*client};
    ipc::ResourceGrantCore grants{44, &backend};
    ASSERT_TRUE(grants.resume_grants(44, 1, Clock::now()));
    ASSERT_TRUE(eventually([&] { backend.poll(grants); return grants.state_of(wifi) == ipc::ResourceState::idle; }));
    ASSERT_TRUE(grants.grant_resource(owner, 44, "wifi", 0, 0, {}, Clock::now()));
    const auto source = backend.begin(grants, owner);
    ASSERT_TRUE(source);
    // Another connection takes the device between baseline and activation.
    nm->pending = true;
    ASSERT_TRUE(client->acquire_ap(source.value()));
    ASSERT_TRUE(state(State::unavailable));
    const auto cause = client->ap_baseline();
    ASSERT_TRUE(cause);
    EXPECT_EQ(cause.value(), ApBaseline::busy);
    backend.activation_failed(grants);
    EXPECT_FALSE(grants.permits_session(wifi, owner));
    EXPECT_EQ(nm->starts, 0);
    EXPECT_EQ(nm->deactivations, 0);
    nm->pending = false;
    backend.stopped(grants);
    ASSERT_TRUE(eventually([&] {
        backend.poll(grants);
        return grants.state_of(wifi) == ipc::ResourceState::granted;
    }));
    EXPECT_TRUE(grants.permits_session(wifi, owner));
    EXPECT_EQ(nm->deactivations, 0);
}

TEST_F(NmDaemon, ManagedWifiHelperDeathIsNotProofAndWiredResourcesAreUnaffected) {
    start();
    constexpr auto wifi = ipc::ResourceKind::wifi;
    constexpr auto screen = ipc::ResourceKind::screen;
    const core::ConsumerId owner{27};
    wireless_receiver::ManagedWifi backend{*client};
    ipc::ResourceGrantCore grants{45, &backend};
    ASSERT_TRUE(grants.resume_grants(45, 1, Clock::now()));
    ASSERT_TRUE(grants.report_baseline_clean(*grants.pending_retire_fence(screen)));
    ASSERT_TRUE(grants.grant_resource(owner, 45, "screen", 0, 0, {}, Clock::now()));
    ASSERT_TRUE(eventually([&] { backend.poll(grants); return grants.state_of(wifi) == ipc::ResourceState::idle; }));
    ASSERT_TRUE(grants.grant_resource(owner, 45, "wifi", 0, 0, {}, Clock::now()));
    const auto source = backend.begin(grants, owner);
    ASSERT_TRUE(source);
    ASSERT_TRUE(client->acquire_ap(source.value()));
    ASSERT_TRUE(state(State::active));
    ASSERT_TRUE(backend.activated(grants));
    daemon.stop();
    ASSERT_TRUE(eventually([&] {
        backend.monitor(grants);
        return grants.state_of(wifi) == ipc::ResourceState::unproven;
    }));
    EXPECT_TRUE(grants.permits_session(screen, owner));
    EXPECT_FALSE(grants.grant_resource(owner, 45, "wifi", 0, 0, {}, Clock::now()));
    backend.stopped(grants);
    // A new owner on the same private bus still has to inspect the firewall.
    boundary->fail_listing = true;
    daemon.start({std::string{AA_HELPER_BUILD} + "/aa-system-helper", "--private-bus", address,
                  directory.string(), "--combined", (directory / "commands").string()});
    const auto before = boundary->calls.load();
    ASSERT_TRUE(eventually([&] { backend.poll(grants); return boundary->calls > before; }));
    EXPECT_EQ(grants.state_of(wifi), ipc::ResourceState::unproven);
    boundary->fail_listing = false;
    ASSERT_TRUE(eventually([&] { backend.poll(grants); return grants.state_of(wifi) == ipc::ResourceState::idle; }));
    EXPECT_TRUE(grants.permits_session(screen, owner));
}

class ManagedWifiDelay : public NmDaemon {
protected:
    enum class Closing { session, revoke, replace };
    void delayed_stop(Closing closing) {
        start();
        constexpr auto wifi = ipc::ResourceKind::wifi;
        const core::ConsumerId owner{31};
        wireless_receiver::ManagedWifi backend{*client};
        ipc::ResourceGrantCore grants{46, &backend};
        ASSERT_TRUE(grants.resume_grants(46, 1, Clock::now()));
        ASSERT_TRUE(eventually([&] { backend.poll(grants); return grants.state_of(wifi) == ipc::ResourceState::idle; }));
        const auto grant = grants.grant_resource(owner, 46, "wifi", 0, 0, {}, Clock::now());
        ASSERT_TRUE(grant);
        const auto source = backend.begin(grants, owner);
        ASSERT_TRUE(source);
        ASSERT_TRUE(client->acquire_ap(source.value()));
        ASSERT_TRUE(state(State::active));
        ASSERT_TRUE(backend.activated(grants));

        nm->deactivate_delay_ms = 700;
        auto expected = grant.value();
        if (closing == Closing::revoke) {
            ASSERT_TRUE(grants.revoke_resource(owner, 46, "wifi", grant.value(), 5000, "user", Clock::now()));
            expected = 0;
        } else if (closing == Closing::replace) {
            const auto next = grants.grant_resource(owner, 46, "wifi", 0, grant.value(), {}, Clock::now());
            ASSERT_TRUE(next);
            expected = next.value();
        }
        backend.stopped(grants);
        ASSERT_TRUE(eventually([&] { return nm->deactivations == 1; }));
        const auto progress = client->ap_baseline();
        ASSERT_TRUE(progress);
        EXPECT_EQ(progress.value(), ApBaseline::pending);
        EXPECT_TRUE(boundary->table);
        EXPECT_TRUE(boundary->quarantined);
        bool unproven = false;
        ASSERT_TRUE(eventually([&] {
            backend.poll(grants);
            unproven |= grants.state_of(wifi) == ipc::ResourceState::unproven;
            return !grants.pending_retire_fence(wifi);
        }));
        EXPECT_FALSE(unproven);
        EXPECT_EQ(grants.state_of(wifi), expected ? ipc::ResourceState::granted : ipc::ResourceState::idle);
        const auto resources = grants.get_resources(owner, Clock::now());
        EXPECT_EQ(resources.at("wifi.grant"), std::to_string(expected));
        EXPECT_FALSE(boundary->table);
        EXPECT_EQ(nm->deactivations, 1);
    }
};

TEST_F(ManagedWifiDelay, SessionEndPreservesGrant) { delayed_stop(Closing::session); }
TEST_F(ManagedWifiDelay, RevokeWaitsForProof) { delayed_stop(Closing::revoke); }
TEST_F(ManagedWifiDelay, ReplacementSurvivesDeactivation) { delayed_stop(Closing::replace); }

// Keep the delay outside the private command socket's own 500 ms timeout.
class SlowListing final : public Commands {
public:
    explicit SlowListing(const std::string& path) : delegate(private_commands(path)) {}
    core::Result<std::string> run(const std::vector<std::string>& args, const std::string& input) override {
        if (args.size() == 4 && args[2] == "tables") {
            ++listings;
            std::this_thread::sleep_for(550ms);
        }
        return delegate->run(args, input);
    }
    std::atomic<int> listings{};
private:
    std::unique_ptr<Commands> delegate;
};

TEST_F(ManagedWifiDelay, SlowInspectionSurvivesPendingReply) {
    auto commands = std::make_unique<SlowListing>((directory / "commands").string());
    const auto* observed = commands.get();
    Backend backend{Policy{"wlan-test", "US", 5277, (directory / "state").string(), ::getuid()},
                    address, std::move(commands)};
    // In-flight pickup: second poll joins the running inspection and receives clean.
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    EXPECT_EQ(backend.ap_baseline(), ApBaseline::clean);
    EXPECT_EQ(observed->listings, 1);
    // Completed-before-poll pickup across multiple 100 ms idle worker ticks.
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    std::this_thread::sleep_for(450ms);
    EXPECT_EQ(backend.ap_baseline(), ApBaseline::clean);
    EXPECT_EQ(observed->listings, 2);
    // Intervening cleanup invalidates the retained sample so the next poll re-inspects.
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    std::this_thread::sleep_for(200ms);
    backend.cleanup();
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    EXPECT_EQ(backend.ap_baseline(), ApBaseline::clean);
    EXPECT_EQ(observed->listings, 4);
    // NM stop after completion invalidates the retained clean sample.
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    std::this_thread::sleep_for(450ms);
    nm->stop();
    EXPECT_EQ(backend.ap_baseline(), ApBaseline::unavailable);
    EXPECT_EQ(observed->listings, 5);
    nm = std::make_unique<NetworkManager>(address, *boundary);
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    EXPECT_EQ(backend.ap_baseline(), ApBaseline::clean);
    EXPECT_EQ(observed->listings, 6);
    // NM owner change after completion also invalidates the retained clean sample
    // until the current owner proves clean.
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    std::this_thread::sleep_for(450ms);
    nm->stop();
    nm = std::make_unique<NetworkManager>(address, *boundary);
    EXPECT_EQ(backend.ap_baseline(), ApBaseline::unavailable);
    EXPECT_EQ(observed->listings, 7);
    ASSERT_EQ(backend.ap_baseline(), ApBaseline::pending);
    EXPECT_EQ(backend.ap_baseline(), ApBaseline::clean);
    EXPECT_EQ(observed->listings, 8);
}
