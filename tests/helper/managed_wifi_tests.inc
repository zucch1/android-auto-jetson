// SPDX-License-Identifier: GPL-3.0-or-later
// Runs only against the private NM, BlueZ and firewall fixtures.
TEST_F(NmDaemon, BothManagedBaselinesFollowTheHelperDuringFirstUsbSelection) {
    using ipc::ResourceKind;
    using ipc::ResourceState;
    constexpr auto wifi = ResourceKind::wifi;
    constexpr auto bluetooth = ResourceKind::bluetooth;
    const std::vector<std::string> args{std::string{AA_HELPER_BUILD} + "/aa-system-helper",
        "--private-bus", address, directory.string(), "--combined", (directory / "commands").string(), "--managed"};
    auto connection = BusClient::private_bus_for_test(address, *store);
    ASSERT_TRUE(connection);
    client = std::move(connection.value());
    wireless_receiver::ManagedWifi ap{*client};
    wireless_receiver::ManagedBluetooth bt{*client};
    wireless_receiver::ManagedResourceHooks hooks{&ap, &bt};
    ipc::test::FakePeerCredentials credentials;
    ipc::test::RecordingEventSink events;
    ipc::test::SequencePairingIds ids;
    ipc::test::RecordingPhoneDirectory phones;
    ipc::ProjectionPolicy policy;
    ipc::ControlServiceDeps deps{credentials, events, ids, phones};
    deps.resource_proof_hooks = &hooks;
    deps.projection_policy = &policy;
    const ipc::BusName sender{":1.40"}, name{"org.custom.Consumer"};
    credentials.add_connection(sender, ::getuid());
    credentials.set_owner(name, sender);
    phones.listed_phones = std::vector<std::map<std::string, std::string>>{
        {{"phone_id", "7"}, {"transport", "wired"}}};
    ipc::ControlService service{{::getuid(), true, {ipc::ResourceMode::managed, name.value}, 42}, deps};
    const auto registration = service.register_consumer(sender, name);
    ASSERT_TRUE(registration);
    const auto owner = registration.value();
    auto& grants = *service.resource_grants();
    const auto poll = [&] { ap.poll(grants); bt.poll(grants); };
    const auto both = [&](ResourceState state) {
        return grants.state_of(wifi) == state && grants.state_of(bluetooth) == state;
    };
    ASSERT_TRUE(grants.resume_grants(42, 1, Clock::now()));
    ASSERT_TRUE(eventually([&] {
        poll();
        const auto fields = grants.get_resources(owner, Clock::now());
        return fields.at("wifi.reason") == "helper_unavailable" &&
               fields.at("bluetooth.reason") == "helper_unavailable";
    }));
    EXPECT_TRUE(both(ResourceState::unproven));
    ASSERT_TRUE(service.start_session(sender, 42, "wired", {7}));
    const auto selected = service.selected_session();
    ASSERT_TRUE(selected);
    daemon.start(args);
    ASSERT_TRUE(eventually([&] { poll(); return both(ResourceState::idle); }, 6s));
    for (const auto* kind : {"wifi", "bluetooth"})
        ASSERT_TRUE(grants.grant_resource(owner, 42, kind, 0, 0, {}, Clock::now()));

    // A fast replacement between health samples. Reconciliation adopts
    // the new owner before either poller can see an RPC failure.
    daemon.stop();
    daemon.start(args);
    ASSERT_TRUE(eventually([&] { return client->reconcile_bonds({}, true).has_value(); }));
    poll();
    EXPECT_TRUE(both(ResourceState::unproven));
    ASSERT_TRUE(eventually([&] { poll(); return both(ResourceState::idle); }, 6s));
    EXPECT_EQ(service.selected_session(), selected);
    EXPECT_EQ(nm->starts, 0);
}

TEST_F(NmDaemon, BothManagedBaselinesWithHelperAlreadyRunning) {
    daemon.start({std::string{AA_HELPER_BUILD} + "/aa-system-helper", "--private-bus", address,
                  directory.string(), "--combined", (directory / "commands").string(), "--managed"});
    auto connection = BusClient::private_bus_for_test(address, *store);
    ASSERT_TRUE(connection);
    client = std::move(connection.value());
    ASSERT_TRUE(eventually([&] { return client->status(Action::ap_status).has_value(); }));
    wireless_receiver::ManagedWifi ap{*client};
    wireless_receiver::ManagedBluetooth bt{*client};
    ipc::ResourceGrantCore grants{43};
    ASSERT_TRUE(eventually([&] {
        ap.poll(grants);
        bt.poll(grants);
        return grants.state_of(ipc::ResourceKind::wifi) == ipc::ResourceState::idle &&
               grants.state_of(ipc::ResourceKind::bluetooth) == ipc::ResourceState::idle;
    }, 6s));
}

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
    explicit SlowListing(const std::string& path, std::chrono::milliseconds delay = 550ms)
        : delay_(delay), delegate(private_commands(path)) {}
    core::Result<std::string> run(const std::vector<std::string>& args, const std::string& input) override {
        if (args.size() == 4 && args[2] == "tables") {
            ++listings;
            std::this_thread::sleep_for(delay_);
        }
        return delegate->run(args, input);
    }
    std::atomic<int> listings{};
private:
    std::chrono::milliseconds delay_;
    std::unique_ptr<Commands> delegate;
};

class SlowOwnerBusProxy final {
public:
    std::atomic<int> owner_calls{};
    std::atomic<int> first_delivery_delay_ms{};
    std::atomic<int> next_delivery_delay_ms{};
    SlowOwnerBusProxy(const std::string& upstream_address, const std::string& socket_path)
        : listen_path_(socket_path), proxy_address_("unix:path=" + socket_path) {
        listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        EXPECT_GE(listen_fd_, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        EXPECT_LT(socket_path.size(), sizeof(addr.sun_path));
        std::copy(socket_path.begin(), socket_path.end(), addr.sun_path);
        EXPECT_EQ(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
        EXPECT_EQ(::listen(listen_fd_, 8), 0);
        worker_ = std::jthread{[this, upstream_address](const std::stop_token& stop) {
            std::vector<std::jthread> relays;
            while (!stop.stop_requested()) {
                ::pollfd event{listen_fd_, POLLIN, 0};
                if (::poll(&event, 1, 10) != 1) continue;
                const int client = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
                if (client < 0) continue;
                const int upstream = connect_upstream(upstream_address);
                if (upstream < 0) { ::close(client); continue; }
                relays.emplace_back([this, client, upstream](const std::stop_token& relay_stop) {
                    relay(client, upstream, relay_stop);
                    ::close(client);
                    ::close(upstream);
                });
            }
            for (auto& thread : relays) thread.request_stop();
        }};
    }
    ~SlowOwnerBusProxy() {
        worker_.request_stop();
        worker_.join();
        if (listen_fd_ >= 0) ::close(listen_fd_);
        ::unlink(listen_path_.c_str());
    }
    const std::string& address() const { return proxy_address_; }
private:
    static int connect_upstream(const std::string& bus_address) {
        const auto extract = [&](const std::string_view key) -> std::string {
            const auto pos = bus_address.find(key);
            if (pos == std::string::npos) return {};
            const auto start = pos + key.size();
            const auto end = bus_address.find(',', start);
            return bus_address.substr(start, end == std::string::npos ? end : end - start);
        };
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        socklen_t length{};
        if (const auto path = extract("unix:path="); !path.empty()) {
            if (path.size() >= sizeof(addr.sun_path)) return -1;
            std::copy(path.begin(), path.end(), addr.sun_path);
            length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
        } else if (const auto abstract = extract("unix:abstract="); !abstract.empty()) {
            if (abstract.size() + 1 > sizeof(addr.sun_path)) return -1;
            addr.sun_path[0] = '\0';
            std::copy(abstract.begin(), abstract.end(), addr.sun_path + 1);
            length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + abstract.size());
        } else {
            return -1;
        }
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), length) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    }
    static bool send_all(int fd, const char* data, std::size_t size) {
        std::size_t sent = 0;
        while (sent < size) {
            const auto n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
            if (n <= 0) return false;
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }
    static void sleep_interruptible(int delay_ms, const std::stop_token& stop) {
        const auto until = Clock::now() + std::chrono::milliseconds{delay_ms};
        while (!stop.stop_requested() && Clock::now() < until)
            std::this_thread::sleep_for(5ms);
    }
    void relay(int client, int upstream, const std::stop_token& stop) {
        std::array<char, 8192> buffer{};
        while (!stop.stop_requested()) {
            ::pollfd fds[2]{{client, POLLIN, 0}, {upstream, POLLIN, 0}};
            const int ready = ::poll(fds, 2, 10);
            if (ready <= 0) continue;
            if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                const auto n = ::recv(client, buffer.data(), buffer.size(), 0);
                if (n <= 0) return;
                const std::string_view view{buffer.data(), static_cast<std::size_t>(n)};
                if (view.find("GetNameOwner") != std::string_view::npos) {
                    const int call = ++owner_calls;
                    const int delay = call == 4 ? first_delivery_delay_ms.load()
                                    : call >= 5 ? next_delivery_delay_ms.load() : 0;
                    if (delay > 0) sleep_interruptible(delay, stop);
                }
                if (!send_all(upstream, buffer.data(), static_cast<std::size_t>(n))) return;
            }
            if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
                const auto n = ::recv(upstream, buffer.data(), buffer.size(), 0);
                if (n <= 0) return;
                if (!send_all(client, buffer.data(), static_cast<std::size_t>(n))) return;
            }
        }
    }
    std::string listen_path_;
    std::string proxy_address_;
    int listen_fd_{-1};
    std::jthread worker_;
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

TEST_F(ManagedWifiDelay, SlowOwnerLookupStaysWithinRpcBudget) {
    SlowOwnerBusProxy proxy{address, (directory / "nm-bus").string()};
    proxy.first_delivery_delay_ms = 180;
    proxy.next_delivery_delay_ms = 120;
    auto commands = std::make_unique<SlowListing>((directory / "commands").string(), 350ms);
    const auto* observed = commands.get();
    Backend ap{Policy{"wlan-test", "US", 5277, (directory / "state").string(), ::getuid()},
               proxy.address(), std::move(commands)};
    const int fd = ::open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    const auto digest = crypto_adapter::hash_executable(fd, Clock::now() + 1s);
    ::close(fd);
    ASSERT_TRUE(digest);
    auto service = BusService::private_bus(address, {::getuid(), digest.value()}, ap);
    ASSERT_TRUE(service);
    std::jthread pump{[&](const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            if (!service.value().cycle()) return;
        }
    }};
    auto connected = BusClient::private_bus_for_test(address, *store);
    ASSERT_TRUE(connected);
    // Inspection completes around 360 ms; the delayed owner check exceeds the
    // remaining ~90 ms of the 450 ms backend budget, so the RPC returns pending
    // well inside BusClient's 750 ms timeout and retains the completed sample.
    const auto first = connected.value()->ap_baseline();
    ASSERT_TRUE(first);
    EXPECT_EQ(first.value(), ApBaseline::pending);
    EXPECT_EQ(observed->listings, 1);
    EXPECT_GE(proxy.owner_calls.load(), 4);
    // The next poll gets a fresh budget, verifies the same owner on the
    // already-open connection, and delivers clean without re-inspecting.
    const auto second = connected.value()->ap_baseline();
    ASSERT_TRUE(second);
    EXPECT_EQ(second.value(), ApBaseline::clean);
    EXPECT_EQ(observed->listings, 1);
    EXPECT_GE(proxy.owner_calls.load(), 5);
    pump.request_stop();
    pump.join();
}
