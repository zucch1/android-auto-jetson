// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/helper/BusClient.hpp>
#include <aa/helper/BusService.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include "../../tools/wireless-receiver/ManagedBluetooth.hpp"
#include "../trust/syscall_faults.hpp"
#include <fstream>
#include <future>
#include <cstdlib>
#include <charconv>
#include <iostream>
#include <sstream>
#include <poll.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace aa;
using namespace aa::helper;
class RecordingBackend final : public Backend {
public:
    explicit RecordingBackend(const char* path) : path_(path) {}
    core::Result<State> apply(Action action, std::uint32_t) override {
        if ((action == Action::release_ap && std::getenv("AA_HELPER_HOLD_RELEASE")) ||
            (action == Action::ap_status && std::getenv("AA_HELPER_HOLD_STATUS"))) {
            std::cout << "entered\n" << std::flush;
            ::pollfd input{STDIN_FILENO, POLLIN, 0};
            std::string release;
            if (::poll(&input, 1, 5000) <= 0 || !std::getline(std::cin, release) || release != "release")
                return Error{ErrorCode::helper_unavailable};
        }
        std::ofstream{path_, std::ios::app} << "effect " << static_cast<std::uint32_t>(action) << '\n';
        if (action == Action::release_ap) active_ = false;
        if (action == Action::acquire_ap) active_ = true;
        return active_ ? State::active : State::inactive;
    }
    void cleanup() noexcept override {
        std::ofstream{path_, std::ios::app} << "cleanup\n";
        active_ = false;
    }
    core::Result<ObservedPeer> observe() override { return ObservedPeer{123, {"02:00:00:00:00:01", "fixture-adapter"}}; }
    core::Result<State> authorize(std::uint64_t handle) override {
        if (handle != 123) return Error{ErrorCode::helper_rejected};
        const auto effect = apply(Action::open_pairing, 0);
        return effect ? core::Result<State>{State::active} : effect;
    }
    core::Result<State> reconnect_peer(std::uint64_t) override { return State::active; }
    core::Result<void> revoke_peer(const PeerIdentity&) override { return {}; }
    // Admits no bond: an approval is always unadmitted, so its one phone can be enrolled again.
    // (A constant: the client leaves "fixture-adapter" identities out of the set it sends.)
    core::Result<std::uint64_t> reconcile_bonds(const std::vector<PeerIdentity>&) override { return std::uint64_t{1}; }
    core::Result<void> revoke(std::uint64_t) override { cleanup(); return {}; }
private:
    const char* path_;
    bool active_{};
};
class Legacy190BluetoothBackend final : public Backend {
public:
    core::Result<State> apply(Action action, std::uint32_t) override {
        if (action == Action::retire_bluetooth) return Error{ErrorCode::helper_protocol_mismatch};
        if (action == Action::profile_status) return State::inactive;
        return Error{ErrorCode::helper_rejected};
    }
    void cleanup() noexcept override {}
    BluetoothBaseline bluetooth_baseline() override { return BluetoothBaseline::clean; }
};
class FixtureConfirmation final : public Confirmation {
public:
    FixtureConfirmation(Confirmation& target, bool comparison) : target_(target), comparison_(comparison) {}
    bool requires_comparison() const override { return comparison_; }
    core::Result<std::optional<PeerIdentity>> prepare(core::ConsumerId g, core::PairingRequestId r) override { return target_.prepare(g, r); }
    core::Result<std::uint64_t> prepare_adopt(core::ConsumerId g, core::PairingRequestId r, const PeerIdentity& p) override {
        return target_.prepare_adopt(g, r, p);
    }
    core::Result<void> provisional_adopt(core::ConsumerId g, core::PairingRequestId r, std::uint64_t t) override {
        return target_.provisional_adopt(g, r, t);
    }
    core::Result<void> commit_adopt(core::ConsumerId g, core::PairingRequestId r, std::uint64_t t, std::uint64_t m) override {
        if (exit_before_commit) std::_Exit(9);
        if (hold_commit) return Error{ErrorCode::helper_unavailable};
        return target_.commit_adopt(g, r, t, m);
    }
    core::Result<void> abort_adopt(core::ConsumerId g, core::PairingRequestId r, std::uint64_t t) override {
        return target_.abort_adopt(g, r, t);
    }
    core::Result<bool> adopt_committed(const PeerIdentity& peer) override {
        return target_.adopt_committed(peer);
    }
    core::Result<void> confirmed(core::ConsumerId g, core::PairingRequestId r) override { return target_.confirmed(g, r); }
    core::Result<PairingComparison> comparison(core::ConsumerId g, core::PairingRequestId r) override { return target_.comparison(g, r); }
    core::Result<void> respond_comparison(core::ConsumerId g, core::PairingRequestId r, ComparisonResponse response) override { return target_.respond_comparison(g, r, response); }
    core::Result<bool> bond_confirmed(core::ConsumerId g, core::PairingRequestId r) override { return target_.bond_confirmed(g, r); }
    core::Result<void> bond_acknowledged(core::ConsumerId g, core::PairingRequestId r) override {
        const auto acknowledged = target_.bond_acknowledged(g, r);
        // Process exit at the boundary between the helper's acknowledgement and the store commit.
        if (acknowledged && exit_after_acknowledgement) std::_Exit(9);
        return acknowledged;
    }
    core::Result<void> bond_committed(core::ConsumerId g, core::PairingRequestId r) override {
        // Process exit after the durable trust write, before the commit is sent (crash window 1).
        if (exit_before_commit) std::_Exit(9);
        if (hold_commit) return Error{ErrorCode::helper_unavailable};
        return target_.bond_committed(g, r);
    }
    bool reconciles() const override { return target_.reconciles(); }
    core::Result<std::uint64_t> reconcile_bonds(const std::vector<PeerIdentity>& approved, bool force) override {
        ++reconciliations;
        return target_.reconcile_bonds(approved, force);
    }
    bool exit_after_acknowledgement{}, hold_commit{}, exit_before_commit{};
    int reconciliations{};
    core::Result<void> cancel(core::ConsumerId g, core::PairingRequestId r) override { return target_.cancel(g, r); }
    void teardown(core::ConsumerId g) override { target_.teardown(g); }
    RevocationAttempt forgotten_v1(const RevocationV1& s, const RevocationProgress& p) override { return target_.forgotten_v1(s, p); }
private:
    Confirmation& target_;
    bool comparison_;
};
int receiver(const char* address, const std::filesystem::path& store_path, bool bluez, bool managed = false) {
    trust::ApprovedPhoneStore store{store_path};
    if (!store.load()) return 2;
    trust::SteadyClock clock;
    trust::PairingPolicy phones{store, clock};
    const trust::TransportIdentity identity{bluez ? trust::WirelessIdentity{"02:00:00:00:00:01", "02:00:00:00:00:AA"} :
                                                   trust::WirelessIdentity{"02:00:00:00:00:01", "fixture-adapter"}};
    ipc::RandomPairingIdSource ids;
    auto helper = BusClient::private_bus_for_test(address, store);
    if (!helper) return 3;
    FixtureConfirmation confirmation{*helper.value(), bluez};
    wireless_receiver::ManagedBluetooth bluetooth{*helper.value()};
    ipc::ControlServiceConfig cfg{::getuid()};
    if (managed) {
        cfg.resource_mode = {ipc::ResourceMode::managed, "org.custom.BluezConsumer"};
        cfg.resource_incarnation = 77;
    }
    ipc::ControlBusService::Deps deps{ids, phones, &confirmation};
    if (managed) deps.resource_proof_hooks = &bluetooth;
    // While stopped, no timed revocation retry comes due: only an explicit ForgetPhone acts.
    std::optional<std::chrono::steady_clock::time_point> stopped_clock;
    deps.clock = [&stopped_clock] { return stopped_clock.value_or(std::chrono::steady_clock::now()); };
    auto service = ipc::ControlBusService::start(cfg, deps);
    if (!service) return 4;
    struct Worker {
        core::CancellationSource cancellation;
        std::future<unsigned int> result;
        std::jthread thread;
    };
    Worker first, second;
    std::cout << "ready\n" << std::flush;
    for (;;) {
        if (managed) {
            if (auto* grants = service.value().service().resource_grants()) {
                bluetooth.poll(*grants);
                bluetooth.monitor(*grants);
            }
        }
        if (!service.value().cycle(core::Milliseconds{10})) return 5;
        ::pollfd input{STDIN_FILENO, POLLIN, 0};
        if (::poll(&input, 1, 0) <= 0) continue;
        std::string command;
        if (!std::getline(std::cin, command)) return 0;
        core::Result<void> result{Error{ErrorCode::invalid_argument}};
        if (command.starts_with("worker-")) {
            auto& worker = command == "worker-release" ? first : second;
            if (worker.thread.joinable()) return 6;
            worker.cancellation = core::CancellationSource{};
            std::promise<unsigned int> response;
            worker.result = response.get_future();
            std::promise<pid_t> started;
            auto tid = started.get_future();
            worker.thread = std::jthread{[&, command, response = std::move(response), started = std::move(started)]() mutable {
                started.set_value(::gettid());
                if (command == "worker-status") {
                    const auto reply = helper.value()->status(Action::ap_status);
                    response.set_value(reply ? 0U : static_cast<unsigned int>(reply.error().code()));
                } else {
                    const Request request{command == "worker-release" ? Operation::teardown_access_point :
                                          Operation::ensure_access_point, 36};
                    const auto reply = helper.value()->call(request, core::Milliseconds{command == "worker-timeout" ? 100 : 1000},
                                                           worker.cancellation.get_token());
                    response.set_value(reply ? 0U : static_cast<unsigned int>(reply.error().code()));
                }
            }};
            std::cout << ::getpid() << ' ' << tid.get() << '\n' << std::flush;
            continue;
        } else if (command == "stop-worker") {
            second.cancellation.request_stop();
            result = {};
        } else if (command == "join-first" || command == "join-second") {
            auto& worker = command == "join-first" ? first : second;
            if (worker.result.wait_for(std::chrono::seconds(2)) != std::future_status::ready) return 7;
            std::cout << worker.result.get() << '\n' << std::flush;
            worker.thread.join();
            continue;
        } else if (command == "duplicate-confirm") {
            if (!helper.value()->prepare(core::ConsumerId{777}, core::PairingRequestId{888})) return 8;
            if (!helper.value()->confirmed(core::ConsumerId{777}, core::PairingRequestId{888})) return 8;
            result = helper.value()->confirmed(core::ConsumerId{777}, core::PairingRequestId{888});
        } else if (command == "acquire" || command == "pair" || command == "release" || command == "wrong-source" ||
            command == "unregister-profile" || command == "register-profile" ||
            command == "cancelled" || command == "timeout") {
            const auto op = command == "unregister-profile" ? Operation::unregister_bluez_profile :
                            command == "register-profile" ? Operation::register_bluez_profile :
                            command == "pair" ? Operation::open_pairing_window :
                            command == "release" ? Operation::teardown_access_point : Operation::ensure_access_point;
            Request request{op, 36};
            if (command == "wrong-source") {
                request.consumer_generation = core::ConsumerId{999};
                request.confirmation_source = core::PairingRequestId{999};
            }
            core::CancellationSource cancellation;
            if (command == "cancelled") cancellation.request_stop();
            const auto response = helper.value()->call(request, core::Milliseconds{command == "timeout" ? 0 : 1000}, cancellation.get_token());
            result = response ? core::Result<void>{} : core::Result<void>{response.error()};
        } else if (command == "reconciliations") {
            std::cout << confirmation.reconciliations << '\n' << std::flush;
            continue;
        } else if (command == "exit-after-ack" || command == "hold-commit" || command == "release-commit" ||
                   command == "exit-before-commit") {
            if (command == "exit-after-ack") confirmation.exit_after_acknowledgement = true;
            else if (command == "exit-before-commit") confirmation.exit_before_commit = true;
            else confirmation.hold_commit = command == "hold-commit";
            result = {};
        } else if (command == "fault-dir" || command == "fault-temp" || command == "fault-clear") {
            using trust::test::faults::Fault;
            trust::test::faults::arm(command == "fault-dir" ? Fault::dir_fsync :
                                     command == "fault-temp" ? Fault::temp_fsync : Fault::none);
            result = {};
        } else if (command == "stop-clock" || command == "start-clock") {
            if (command == "stop-clock") stopped_clock = std::chrono::steady_clock::now();
            else stopped_clock.reset();
            result = {};
        } else if (command == "pending-revocations") {
            std::cout << service.value().service().pending_revocations() << '\n' << std::flush;
            continue;
        } else if (command.starts_with("progress ") || command.starts_with("retirements ")) {
            std::uint64_t phone{};
            const bool retirements = command.starts_with("retirements ");
            const auto text = command.substr(retirements ? 12 : 9);
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), phone);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return 9;
            const auto progress = service.value().service().revocation_progress(core::PhoneId{phone});
            if (!progress) std::cout << "none\n";
            else if (retirements) std::cout << progress->retirements.size() << '\n';
            else std::cout << static_cast<int>(progress->ap) << ' '
                           << (progress->bond ? static_cast<int>(*progress->bond) : -1) << '\n';
            std::cout << std::flush;
            continue;
        } else if (command == "reconnect" || command == "unknown") {
            auto candidate = identity;
            if (command == "unknown") candidate = trust::WirelessIdentity{"02:00:00:00:00:04", "fixture-adapter"};
            const auto response = helper.value()->reconnect(candidate);
            result = response ? core::Result<void>{} : core::Result<void>{response.error()};
        } else if (command == "prepare") {
            const auto response = helper.value()->prepare(core::ConsumerId{777}, core::PairingRequestId{888});
            result = response ? core::Result<void>{} : core::Result<void>{response.error()};
        } else if (command == "reconnect-observed") {
            const auto response = helper.value()->reconnect_observed();
            result = response ? core::Result<void>{} : core::Result<void>{response.error()};
        } else if (command.starts_with("seed-wireless ") || command.starts_with("reconnect-as ")) {
            // seed-wireless|reconnect-as <address> <adapter>: approve, or reconnect, that identity (#244).
            std::istringstream input{command};
            std::string op; trust::WirelessIdentity named;
            input >> op >> named.bond_address >> named.adapter;
            if (op == "seed-wireless") {
                const auto approved = store.approve(named);
                result = approved ? core::Result<void>{} : core::Result<void>{approved.error()};
            } else {
                const auto response = helper.value()->reconnect(named);
                result = response ? core::Result<void>{} : core::Result<void>{response.error()};
            }
        } else if (command == "bootstrap-wait") {
            // GetBootstrapWaitV1 for the reconnect's empty-source lease (consumer generation 1).
            const auto wait = helper.value()->bootstrap_wait({1, 0});
            if (wait) std::cout << "wait " << static_cast<unsigned>(wait.value()) << '\n' << std::flush;
            else std::cout << "error " << static_cast<unsigned>(wait.error().code()) << '\n' << std::flush;
            continue;
        } else if (command == "poll-bootstrap") {
            // PollBootstrapV1 as a 1.4 receiver decodes it: the local_failure the helper sent.
            helper::HandoffFailure failure{helper::HandoffFailure::none};
            const auto polled = helper.value()->poll_bootstrap({1, 0}, failure);
            std::cout << "poll " << (polled ? 0U : static_cast<unsigned>(polled.error().code())) << ' '
                      << static_cast<unsigned>(failure) << '\n' << std::flush;
            continue;
        } else if (command == "status" || command == "usb-status" || command == "modem-status") {
            const auto action = command == "usb-status" ? Action::usb_status :
                                command == "modem-status" ? Action::modem_status : Action::ap_status;
            const auto response = helper.value()->status(action);
            result = response ? core::Result<void>{} : core::Result<void>{response.error()};
        } else if (command == "phone") {
            std::cout << "phone " << (store.phones().empty() ? 0 : store.phones().front().phone_id.value) << '\n' << std::flush;
            continue;
        } else if (command == "seed-wired") {
            const auto approved = store.approve(trust::WiredIdentity{"04e8", "6860", "wired-fixture", "Google", "AA", "wired", "1-2"});
            result = approved ? core::Result<void>{} : core::Result<void>{approved.error()};
        } else if (command == "reload-store") {
            result = store.load();
        } else if (command == "pending-pairings") {
            std::cout << phones.pending_count() << '\n' << std::flush;
            continue;
        } else if (command == "begin-bt" && managed) {
            auto* grants = service.value().service().resource_grants();
            const auto owner = service.value().service().registered_consumer();
            result = grants ? bluetooth.begin(*grants, owner) : core::Result<void>{Error{ErrorCode::session_illegal_transition}};
        } else if (command == "end-bt" && managed) {
            if (auto* grants = service.value().service().resource_grants()) bluetooth.stopped(*grants);
            result = {};
        } else if (command == "bt-baseline") {
            const auto b = helper.value()->bluetooth_baseline();
            if (b) std::cout << "baseline " << static_cast<unsigned>(b.value()) << '\n' << std::flush;
            else std::cout << "error " << static_cast<unsigned>(b.error().code()) << '\n' << std::flush;
            continue;
        } else if (command == "profile-status") {
            const auto s = helper.value()->status(Action::profile_status);
            if (s) std::cout << "state " << static_cast<unsigned>(s.value()) << '\n' << std::flush;
            else std::cout << "error " << static_cast<unsigned>(s.error().code()) << '\n' << std::flush;
            continue;
        } else if (command == "refresh") {
            service.value().service().refresh_consumer_owner();
            result = {};
        } else if (command == "quit") return 0;
        std::cout << (result ? 0 : static_cast<unsigned int>(result.error().code())) << '\n' << std::flush;
    }
}
}
int main(int argc, char** argv) {
    if (argc != 5) return 2;
    if (std::string{argv[1]} == "receiver") {
        const std::string mode{argv[4]};
        return receiver(argv[2], argv[3], mode == "bluez" || mode == "managed-bluez", mode == "managed-bluez");
    }
    if (std::string{argv[1]} == "legacy-190-helper") {
        auto policy = aa::helper::IdentityPolicy::load(std::string{argv[3]} + "/session.uid",
                                                     std::string{argv[3]} + "/receiver.sha256", ::getuid());
        if (!policy) return 3;
        Legacy190BluetoothBackend backend;
        auto service = aa::helper::BusService::private_bus(argv[2], policy.value(), backend);
        if (!service) return 4;
        std::cout << "ready\n" << std::flush;
        for (;;) if (!service.value().cycle()) return 5;
    }
    if (std::string{argv[1]} != "helper") return 2;
    auto policy = aa::helper::IdentityPolicy::load(std::string{argv[3]} + "/session.uid",
                                                 std::string{argv[3]} + "/receiver.sha256", ::getuid());
    if (!policy) return 3;
    RecordingBackend backend{argv[4]};
    auto service = aa::helper::BusService::private_bus(argv[2], policy.value(), backend);
    if (!service) return 4;
    std::cout << "ready\n" << std::flush;
    for (;;) if (!service.value().cycle()) return 5;
}
