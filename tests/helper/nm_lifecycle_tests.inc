// SPDX-License-Identifier: GPL-3.0-or-later
// Uses the private composed NM fixture in nm_test.cpp; no production attestation.
class CompletedLifecycle : public NmDaemon {
protected:
    Clock::time_point began{Clock::now()};
    std::atomic<std::int64_t> elapsed{};
    std::unique_ptr<BluezBackend> bluetooth;
    std::unique_ptr<Backend> ap;
    std::unique_ptr<BackendRouter> router;
    std::optional<BusService> service;
    std::jthread pump;
    HandoffFailure failure{};
    Source source{1, 1};
    void SetUp() override {
        NmDaemon::SetUp();
        bluetooth = std::make_unique<BluezBackend>(address, [this] { return began + std::chrono::milliseconds{elapsed.load()}; }, directory.string(), ::getuid());
        ap = std::make_unique<Backend>(Policy{"wlan-test", "US", 5277, (directory / "state").string(), ::getuid()}, address,
            private_commands((directory / "commands").string()));
        router = std::make_unique<BackendRouter>(BackendRouter::Routes{*ap, *bluetooth});
        const auto digest = read_text(directory / "receiver.sha256");
        auto created = BusService::private_bus(address, {::getuid(), digest.substr(0, 64)}, *router); ASSERT_TRUE(created);
        service.emplace(std::move(created.value()));
        pump = std::jthread{[this](const std::stop_token& stop) { while (!stop.stop_requested()) if (!service->cycle()) return; }};
        auto connection = BusClient::private_bus_for_test(address, *store); ASSERT_TRUE(connection); client = std::move(connection.value());
        acquire(); ASSERT_TRUE(state(State::active)); ASSERT_EQ(bluez.command("paired"), "ok");
    }
    void TearDown() override {
        pump.request_stop(); pump.join(); client.reset(); service.reset(); router.reset(); bluetooth.reset(); ap.reset();
        NmDaemon::TearDown();
    }
    std::uint64_t accept() {
        EXPECT_EQ(bluez.command("NewConnection"), "allowed");
        const auto peer = client->poll_bootstrap(source, failure);
        EXPECT_TRUE(peer); return peer ? peer.value().handle : 0;
    }
    void begin(std::uint64_t handle) {
        ASSERT_TRUE(client->get_ap_credentials(source, handle));
        ASSERT_TRUE(client->authorize_bootstrap(source, handle, true, true));
        EXPECT_TRUE(eventually([&] { return bluez.command("wire-read") != "open"; }));
        ASSERT_EQ(bluez.command("wire-send 00000002"), "ok");
        EXPECT_TRUE(eventually([&] { return bluez.command("wire-read") != "open"; }));
    }
    void complete(std::uint64_t handle) {
        begin(handle); ASSERT_EQ(bluez.command("wire-send 000200071800000200060800"), "ok");
        // ~1 s quiet: the helper (one record per pump) has completed; BlueZ keeps the channel (#161).
        for (int quiet = 0; quiet < 5; ++quiet) { ASSERT_EQ(bluez.command("wire-read"), "open"); }
    }
    void retired(std::uint64_t handle) {
        EXPECT_FALSE(client->poll_bootstrap(source, failure));
        EXPECT_FALSE(client->get_ap_credentials(source, handle));
        EXPECT_FALSE(client->authorize_bootstrap(source, handle, true, true));
    }
};
TEST_F(CompletedLifecycle, CompletedOutlivesBothDeadlinesWhileAdmissionCloses) {
    // Given a fully validated exchange and its original snapshot.
    const auto handle = accept(); const auto original = client->get_ap_credentials({1, 1}, handle); ASSERT_TRUE(original);
    complete(handle);
    // When both old lifetime limits have elapsed.
    elapsed = 61000;
    // Then authority persists, but another RFCOMM socket is not admitted.
    auto current = client->get_ap_credentials({1, 1}, handle); ASSERT_TRUE(current);
    EXPECT_TRUE(current.value() == original.value());
    const auto peer = client->poll_bootstrap({1, 1}, failure); ASSERT_TRUE(peer); EXPECT_EQ(peer.value().handle, handle);
    EXPECT_EQ(bluez.command("NewConnection"), "rejected");
    EXPECT_TRUE(client->authorize_bootstrap({1, 1}, handle, true, true));
    EXPECT_EQ(bluez.command("wire-read"), "closed");
    EXPECT_TRUE(client->authorize_bootstrap({1, 1}, handle, false, false)); retired(handle);
}
TEST_F(CompletedLifecycle, RepeatedAllowDoesNotRestartPendingOrCompletedExchange) {
    // Given an authorized exchange waiting for statuses.
    const auto handle = accept(); begin(handle);
    // When allow is repeated before and after completion.
    EXPECT_TRUE(client->authorize_bootstrap({1, 1}, handle, true, true));
    ASSERT_EQ(bluez.command("wire-send 000200071800000200060800"), "ok");
    // ~1 s quiet: the helper (one record per pump) has completed; BlueZ keeps the channel (#161).
    for (int quiet = 0; quiet < 5; ++quiet) { EXPECT_EQ(bluez.command("wire-read"), "open"); }
    EXPECT_TRUE(client->authorize_bootstrap({1, 1}, handle, true, true));
    // Then no new endpoint is emitted and deny can retire completed authority.
    EXPECT_EQ(bluez.command("wire-read"), "open");
    EXPECT_TRUE(client->authorize_bootstrap({1, 1}, handle, false, false)); retired(handle);
}
// Counts what a steady-state refresh costs (#481): every method call on the private bus, seen by a
// monitor connection. Calls to the bus daemon count too; the receiver's own three are excluded.
class BusCalls final {
public:
    std::atomic<int> total{}, networkmanager{}, inventories{}, endpoints{};
    explicit BusCalls(const std::string& address) {
        bus_ = g_dbus_connection_new_for_address_sync(address.c_str(),
            static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
            G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION), nullptr, nullptr, nullptr);
        if (!bus_) return;
        g_dbus_connection_set_exit_on_close(bus_, FALSE);
        (void)g_dbus_connection_add_filter(bus_, count, this, nullptr);
        const char* rules[]{"type='method_call'", nullptr};
        auto* reply = g_dbus_connection_call_sync(bus_, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus.Monitoring", "BecomeMonitor", g_variant_new("(^asu)", rules, 0U), nullptr,
            G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
        ready = reply != nullptr;
        if (reply) g_variant_unref(reply);
    }
    ~BusCalls() { if (bus_) { (void)g_dbus_connection_close_sync(bus_, nullptr, nullptr); g_object_unref(bus_); } }
    BusCalls(const BusCalls&) = delete;
    BusCalls& operator=(const BusCalls&) = delete;
    bool ready{};
private:
    GDBusConnection* bus_{};
    static GDBusMessage* count(GDBusConnection*, GDBusMessage* message, gboolean incoming, gpointer data) {
        if (!incoming || g_dbus_message_get_message_type(message) != G_DBUS_MESSAGE_TYPE_METHOD_CALL) return message;
        auto& self = *static_cast<BusCalls*>(data);
        const std::string_view member{g_dbus_message_get_member(message)}, path{g_dbus_message_get_path(message)};
        auto* body = g_dbus_message_get_body(message);
        const char *first{}, *second{};
        if (body && g_variant_is_of_type(body, G_VARIANT_TYPE("(s)"))) g_variant_get(body, "(&s)", &first);
        else if (body && g_variant_is_of_type(body, G_VARIANT_TYPE("(ss)"))) g_variant_get(body, "(&s&s)", &first, &second);
        ++self.total;
        if (path.starts_with(root) || (member == "GetNameOwner" && first && std::string_view{first} == manager)) ++self.networkmanager;
        if (member == "GetManagedObjects") ++self.inventories;
        if (second && std::string_view{second} == "AddressData") ++self.endpoints;
        g_object_unref(message);
        return nullptr; // a monitor must never answer
    }
};
TEST_F(CompletedLifecycle, ConfirmedRefreshReadsTheAccessPointOnceAndThePhoneTwice) {
    // Given a hand-off the receiver has confirmed, as during projection.
    const auto handle = accept(); complete(handle);
    ASSERT_TRUE(client->authorize_bootstrap(source, handle, true, false));
    const auto original = client->get_ap_credentials(source, handle); ASSERT_TRUE(original);
    BusCalls calls{address}; ASSERT_TRUE(calls.ready);
    const auto radios = boundary->radios.load();
    // When the receiver refreshes it.
    constexpr int refreshes = 20;
    const auto started = Clock::now();
    for (int i = 0; i < refreshes; ++i) {
        const auto current = client->get_ap_credentials(source, handle); ASSERT_TRUE(current);
        EXPECT_TRUE(current.value() == original.value());
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    std::this_thread::sleep_for(50ms); // the monitor sees the last calls
    const auto iw = boundary->radios - radios;
    const auto total = calls.total - 3 * refreshes;
    std::cout << "per refresh: " << static_cast<double>(total) / refreshes << " D-Bus calls ("
              << static_cast<double>(calls.networkmanager) / refreshes << " for NetworkManager, "
              << static_cast<double>(calls.inventories) / refreshes << " BlueZ inventories), "
              << static_cast<double>(iw) / refreshes << " iw starts, "
              << static_cast<double>(ms) / refreshes << " ms\n";
    // Then each one makes the transmit fence's checks and no others.
    EXPECT_EQ(calls.endpoints, refreshes);
    EXPECT_EQ(calls.inventories, 2 * refreshes);
    // The periodic checks run beside it: per second at most three regulatory and health `iw` pairs,
    // and about twenty D-Bus calls.
    const auto seconds = static_cast<int>(ms / 1000 + 1);
    EXPECT_GE(iw, refreshes);
    EXPECT_LE(iw, refreshes + 6 * seconds);
    EXPECT_LE(total, 25 * refreshes + 30 * seconds);
}
// The last read of the refresh is the one that decides, so a change during it is caught there.
class ConfirmedLoss : public CompletedLifecycle, public ::testing::WithParamInterface<const char*> {};
TEST_P(ConfirmedLoss, NextRefreshIsRefusedAndRestoringRevivesNothing) {
    // Given a confirmed hand-off that refreshes.
    const std::string loss{GetParam()};
    const auto handle = accept(); complete(handle);
    ASSERT_TRUE(client->authorize_bootstrap(source, handle, true, false));
    ASSERT_TRUE(client->get_ap_credentials(source, handle));
    // When the access point, NetworkManager, BlueZ or the phone changes before or during the next one.
    const auto next = nm->address_reads + 1;
    if (loss == "generation") ap->cleanup();
    else if (loss == "ip") nm->changed_ip = true;
    else if (loss == "mac") nm->changed_mac = true;
    else if (loss == "device") nm->device_remapped = true;
    else if (loss == "deactivated") nm->active_now = false, nm->pending = false;
    else if (loss == "channel") boundary->wrong_channel = true;
    else if (loss == "nm-restart-during") nm->release_owner_at_address = next;
    else if (loss == "device-during") nm->replace_device_at_address = next;
    else if (loss == "channel-during") nm->change_channel_at_address = next;
    else if (loss == "revoked") forget_bond();
    else { ASSERT_NE(bluez.command(loss), "rejected"); }
    // Then that refresh is refused.
    EXPECT_FALSE(client->get_ap_credentials(source, handle));
    // And the hand-off stays retired when everything is back.
    nm->changed_ip = nm->changed_mac = nm->device_remapped = false; boundary->wrong_channel = false;
    ASSERT_EQ(bluez.command("acquire-name"), "ok"); ASSERT_EQ(bluez.command("restore"), "ok");
    ASSERT_EQ(bluez.command("paired"), "ok"); retired(handle);
}
INSTANTIATE_TEST_SUITE_P(Terminal, ConfirmedLoss, ::testing::Values(
    "generation", "ip", "mac", "device", "deactivated", "channel", "nm-restart-during", "device-during",
    "channel-during", "revoked", "connected-false", "release-name", "owner-during-inventory", "bond-cycle"));
TEST_F(CompletedLifecycle, UnconfirmedRefreshStillValidatesInFullBeforeTheFence) {
    // Given a completed hand-off the receiver has not confirmed.
    const auto handle = accept(); complete(handle);
    const auto reads = nm->address_reads.load();
    // When it is refreshed, then the snapshot is collected (two reads), rechecked and fenced.
    ASSERT_TRUE(client->get_ap_credentials(source, handle)); EXPECT_EQ(nm->address_reads - reads, 4);
    // A repeated ready authorization is no confirmation.
    ASSERT_TRUE(client->authorize_bootstrap(source, handle, true, true));
    const auto before = nm->address_reads.load();
    ASSERT_TRUE(client->get_ap_credentials(source, handle)); EXPECT_EQ(nm->address_reads - before, 4);
}
class CompletedLoss : public CompletedLifecycle, public ::testing::WithParamInterface<const char*> {};
TEST_P(CompletedLoss, ObservedLossPermanentlyRetiresExactHandle) {
    // Given completed authority.
    const auto handle = accept(); complete(handle);
    ASSERT_TRUE(client->get_ap_credentials({1, 1}, handle));
    // When the captured peer loses continuity.
    ASSERT_NE(bluez.command(GetParam()), "rejected"); retired(handle);
    // Then restoring identical inventory/owner cannot revive it.
    ASSERT_EQ(bluez.command("acquire-name"), "ok"); ASSERT_EQ(bluez.command("restore"), "ok");
    ASSERT_EQ(bluez.command("paired"), "ok"); retired(handle);
}
INSTANTIATE_TEST_SUITE_P(Terminal, CompletedLoss, ::testing::Values(
    // v2.6 supersedes channel-teardown revocation with genuine Connected loss.
    "connected-false", "release-name", "remove", "unpaired", "owner-during-inventory", "recreate", "Release",
    "adapter-recreate", "bond-cycle"));
TEST_F(CompletedLifecycle, CompletedChannelTeardownPreservesPinnedAuthority) {
    // Given a successful real RFCOMM exchange and its pinned activation snapshot.
    const auto handle = accept(); const auto original = client->get_ap_credentials({1, 1}, handle); ASSERT_TRUE(original);
    complete(handle);
    // When BlueZ reports the helper's normal post-completion channel teardown.
    ASSERT_EQ(bluez.command("RequestDisconnection"), "allowed");
    // Then the exact handle, snapshot and completed allow/no-listener no-op survive.
    const auto peer = client->poll_bootstrap({1, 1}, failure); ASSERT_TRUE(peer);
    EXPECT_EQ(peer.value().handle, handle); EXPECT_EQ(failure, HandoffFailure::none);
    const auto current = client->get_ap_credentials({1, 1}, handle); ASSERT_TRUE(current);
    EXPECT_TRUE(current.value() == original.value());
    EXPECT_TRUE(client->authorize_bootstrap({1, 1}, handle, true, false));
    EXPECT_EQ(bluez.command("wire-read"), "open");
}
TEST_F(CompletedLifecycle, CompletedConnectedLossRequiresFreshBootstrap) {
    // Given completed authority with the bond intact throughout both loss forms.
    auto handle = accept(); complete(handle);
    std::uint64_t generation{1};
    for (const auto* loss : {"connected-false", "connected-invalidated"}) {
        // When link continuity is lost and then reports connected again.
        ASSERT_EQ(bluez.command(loss), "ok"); retired(handle);
        ASSERT_EQ(bluez.command("connected-true"), "ok"); retired(handle);
        EXPECT_EQ(bluez.command("NewConnection"), "rejected");
        // Then only a fresh grant and accepted bootstrap can create new authority.
        ASSERT_TRUE(client->cancel(core::ConsumerId{generation}, core::PairingRequestId{generation}));
        ++generation; source = {generation, generation};
        forget_bond(); acquire(generation); ASSERT_TRUE(state(State::active));
        const auto fresh = accept(); ASSERT_NE(fresh, handle);
        EXPECT_FALSE(client->get_ap_credentials(source, handle));
        handle = fresh; complete(handle);
    }
}
TEST_F(CompletedLifecycle, PendingChannelOrConnectedLossRetiresExchange) {
    std::uint64_t generation{1};
    for (const auto* loss : {"RequestDisconnection", "connected-false", "connected-invalidated"}) {
        // Given a real pending exchange that has already delivered credentials.
        const auto handle = accept(); begin(handle);
        // When channel teardown or genuine link loss occurs before completion.
        ASSERT_EQ(bluez.command(loss), std::string_view{loss} == "RequestDisconnection" ? "allowed" : "ok");
        // Then no authority or socket survives, and Connected=true cannot revive it.
        retired(handle); EXPECT_EQ(failure, HandoffFailure::eligibility);
        EXPECT_EQ(bluez.command("wire-read"), "closed");
        ASSERT_EQ(bluez.command("connected-true"), "ok"); retired(handle);
        ASSERT_TRUE(client->cancel(core::ConsumerId{generation}, core::PairingRequestId{generation}));
        ++generation; source = {generation, generation};
        forget_bond(); acquire(generation); ASSERT_TRUE(state(State::active));
    }
}
class CompletedApLoss : public CompletedLifecycle, public ::testing::WithParamInterface<int> {};
TEST_P(CompletedApLoss, ChangedSnapshotCannotTransmitOrRevive) {
    // Given completed authority pinned to the original AP.
    const auto handle = accept(); complete(handle); ASSERT_TRUE(client->get_ap_credentials({1, 1}, handle));
    // When AP generation, endpoint, BSSID, channel or owner changes.
    switch (GetParam()) {
    case 0: ap->cleanup(); break;
    case 1: nm->changed_ip = true; break;
    case 2: nm->changed_mac = true; break;
    case 3: boundary->wrong_channel = true; break;
    case 4: nm->release_owner_at_address = nm->address_reads + 1; break;
    }
    EXPECT_FALSE(client->get_ap_credentials({1, 1}, handle));
    // Then restore never revives the retired handoff.
    nm->changed_ip = false; nm->changed_mac = false; boundary->wrong_channel = false; retired(handle);
}
TEST_P(CompletedApLoss, ChangedSnapshotRejectsCompletedConfirmation) {
    // Given completed authority pinned to the original AP.
    const auto handle = accept(); complete(handle); ASSERT_TRUE(client->get_ap_credentials({1, 1}, handle));
    ASSERT_TRUE(client->authorize_bootstrap({1, 1}, handle, true, false));
    // When the AP changes before the next completed confirmation.
    switch (GetParam()) {
    case 0: ap->cleanup(); break;
    case 1: nm->changed_ip = true; break;
    case 2: nm->changed_mac = true; break;
    case 3: boundary->wrong_channel = true; break;
    case 4: nm->release_owner_at_address = nm->address_reads + 1; break;
    }
    // Then confirmation is not renewing evidence and the handle stays retired after restore.
    EXPECT_FALSE(client->authorize_bootstrap({1, 1}, handle, true, false));
    nm->changed_ip = false; nm->changed_mac = false; boundary->wrong_channel = false; retired(handle);
}
INSTANTIATE_TEST_SUITE_P(Terminal, CompletedApLoss, ::testing::Range(0, 5));
class FailedReplacement : public CompletedLifecycle, public ::testing::WithParamInterface<const char*> {};
TEST_P(FailedReplacement, FailedFreshBootstrapCannotInheritCompletedPredecessor) {
    // Given completed A replaced by accepted, explicitly authorized B.
    const auto a = accept(); complete(a); const auto b = accept(); ASSERT_NE(a, b);
    EXPECT_FALSE(client->get_ap_credentials({1, 1}, a));
    EXPECT_FALSE(client->authorize_bootstrap({1, 1}, a, false, false));
    // When B fails.
    const std::string_view scenario{GetParam()};
    if (scenario == "write") {
        ASSERT_TRUE(client->get_ap_credentials({1, 1}, b));
        ASSERT_EQ(bluez.command("wire-shutdown-read"), "ok");
        ASSERT_TRUE(client->authorize_bootstrap({1, 1}, b, true, true));
    } else {
        begin(b);
        // After the credentials the phone's Wi-Fi join has its own 30 s bound (#170).
        if (scenario == "timeout") elapsed = 31000;
        else { ASSERT_EQ(bluez.command(GetParam()), "ok"); }
    }
    EXPECT_EQ(bluez.command("wire-read"), "closed");
    ASSERT_TRUE(eventually([&] { return !client->poll_bootstrap({1, 1}, failure); }));
    if (scenario == "write") { EXPECT_EQ(failure, HandoffFailure::write); }
    if (scenario == "timeout") { EXPECT_EQ(failure, HandoffFailure::timeout); }
    // Then neither handle is usable; no fallback to A.
    retired(b); EXPECT_FALSE(client->get_ap_credentials({1, 1}, a));
}
INSTANTIATE_TEST_SUITE_P(Terminal, FailedReplacement, ::testing::Values(
    // Negative start status, unparsable start status, connect status 1, EOF, write, timeout.
    "wire-eof", "wire-send 000b000718fbffffffffffffffff01", "wire-send 0001000780", "wire-send 000200071800000200060801",
    "write", "timeout"));
TEST_F(CompletedLifecycle, SourceTeardownRetiresCompletedButPreservesUnrelatedObservation) {
    // Given completed A and an unrelated pending observation bound to B.
    const auto handle = accept(); complete(handle); ASSERT_TRUE(client->get_ap_credentials({1, 1}, handle));
    ASSERT_EQ(bluez.command("observe-other"), "ok");  // B is another phone; A stays admitted
    ASSERT_TRUE(client->prepare(core::ConsumerId{2}, core::PairingRequestId{2}));
    // When A's exact source is invalidated.
    ASSERT_TRUE(client->cancel(core::ConsumerId{1}, core::PairingRequestId{1})); retired(handle);
    // Then B remains usable for a fresh pairing grant/admission.
    EXPECT_TRUE(client->confirmed(core::ConsumerId{2}, core::PairingRequestId{2}));
}
TEST_F(CompletedLifecycle, ReceiverLossCannotRestoreCompletedHandle) {
    // Given completed authority owned by the current receiver connection.
    const auto handle = accept(); complete(handle); ASSERT_TRUE(client->get_ap_credentials({1, 1}, handle));
    // When that connection disappears and an identical executable reconnects.
    client.reset(); ASSERT_TRUE(eventually([&] { return !nm->active_now; }, 5000ms));
    auto connection = BusClient::private_bus_for_test(address, *store); ASSERT_TRUE(connection); client = std::move(connection.value());
    forget_bond(); acquire(2); ASSERT_TRUE(state(State::active));
    // Then inventory, receiver executable and restored AP do not revive the handle.
    EXPECT_FALSE(client->get_ap_credentials({2, 2}, handle));
    EXPECT_FALSE(client->poll_bootstrap({2, 2}, failure));
}
TEST_F(CompletedLifecycle, PrecommitPreservesCompletedBut703RetiresIt) {
    // Given a completed link and the real store/control path.
    const auto handle = accept(); complete(handle);
    const trust::TransportIdentity identity{trust::WirelessIdentity{"02:00:00:00:00:01", "02:00:00:00:00:AA"}};
    const auto phone = store->approve(identity); ASSERT_TRUE(phone);
    trust::SteadyClock clock; trust::PairingPolicy phones{*store, clock};
    ipc::test::FakePeerCredentials peers; ipc::test::RecordingEventSink events; ipc::test::SequencePairingIds ids;
    ipc::ControlService control{{::getuid()}, {peers, events, ids, phones, client.get()}};
    const ipc::BusName caller{":1.900"}, name{"org.custom.Consumer"};
    peers.add_connection(caller, ::getuid()); peers.set_owner(name, caller); ASSERT_TRUE(control.register_consumer(caller, name));
    // When deletion fails before commit, the authority must remain usable.
    {
        const trust::test::faults::ScopedFault fault{trust::test::faults::Fault::renameat};
        const auto result = control.forget_phone(caller, phone.value()); ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(), ErrorCode::trust_store_io);
    }
    EXPECT_TRUE(client->get_ap_credentials({1, 1}, handle));
    // Then a committed-but-not-durable deletion (703) still retires authority.
    {
        const trust::test::faults::ScopedFault fault{trust::test::faults::Fault::dir_fsync};
        const auto result = control.forget_phone(caller, phone.value()); ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code(), ErrorCode::trust_store_not_durable);
    }
    retired(handle); EXPECT_TRUE(store->phones().empty());
}
