// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/config/InstallationMode.hpp>
#ifdef AA_MANAGED_QA
#include "../../tools/managed-qa/Admission.hpp"
#endif
#include "nm/Platform.hpp"
#include <aa/helper/BackendRouter.hpp>
#include <aa/helper/BluezBackend.hpp>
#include <aa/helper/BusService.hpp>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }
} // namespace
int main(int argc, char **argv) {
#ifdef AA_MANAGED_QA
    if (!aa::qa::start(argc, argv, true)) return 2;
#else
    if (!aa::config::standalone_start(argc, argv, "AA-mode-v1:helper")) return 2;
#endif
    // #89 L9: G_DBUS_DEBUG=message/payload makes GDBus print every sent body,
    // including the PSK in AddAndActivateConnection2. Drop it before any GLib
    // or GDBus use; the value is never echoed.
    if (std::getenv("G_DBUS_DEBUG") != nullptr) {
        ::unsetenv("G_DBUS_DEBUG");
        std::cerr << "system-helper: ignoring G_DBUS_DEBUG; GDBus message logging would expose secrets\n";
    }
    bool managed_fixture = false;
    int effective_argc = argc;
    if (effective_argc >= 5 && std::string{argv[effective_argc - 1]} == "--managed") {
        managed_fixture = true;
        --effective_argc;
    }
    const bool fixture =
        (effective_argc == 4 || effective_argc == 5 || (effective_argc == 6 && std::string{argv[4]} == "--combined")) &&
        std::string{argv[1]} == "--private-bus" && ::getuid() != 0 && ::getuid() == ::geteuid();
    if ((argc != 1 || managed_fixture) && !fixture)
        return 2;
#ifdef AA_MANAGED_QA
    // Root-owned files the runner prepares, never the installation's.
    if (argc != 1) return 2;
    managed_fixture = true;
    const std::string directory = "/run/aa-managed-qa";
    const std::string state = directory + "/state";
#else
    const std::string state = fixture ? argv[3] : "/var/lib/aa-system-helper";
    const std::string directory = fixture ? argv[3] : "/etc/android-auto-receiver";
#endif
    const auto policy = aa::helper::IdentityPolicy::load(
        directory + "/session.uid", directory + "/receiver.sha256", fixture ? ::getuid() : 0);
    if (!policy) {
        std::cerr << "system-helper: invalid provisioned identity policy\n";
        return 1;
    }
    const std::string bus_address = fixture ? argv[2] : "unix:path=/run/dbus/system_bus_socket";
    aa::helper::UnavailableBackend unavailable;
    std::unique_ptr<aa::helper::Backend> ap;
    std::unique_ptr<aa::helper::BluezBackend> bluetooth;
    // Explicit standalone fixture modes keep absent capabilities unavailable.
    // Production always constructs both real adapters.
    if (!fixture || effective_argc >= 5) {
        auto provision = aa::helper::nm::load_policy(directory, fixture ? ::getuid() : 0);
        if (!provision) {
            std::cerr << "system-helper: invalid ap.conf; explicitly confirm jurisdiction\n";
            return 1;
        }
#ifdef AA_MANAGED_QA
        provision.value().state_directory = state;
#endif
        ap = std::make_unique<aa::helper::nm::Backend>(
            provision.value(), bus_address,
            fixture ? aa::helper::nm::private_commands(argv[effective_argc - 1])
                    : aa::helper::nm::production_commands());
    }
    if (!fixture || effective_argc != 5) {
        std::chrono::milliseconds refuse_hold{std::chrono::seconds{5}};
        if (fixture) {
            if (const char* env_hold = std::getenv("AA_HELPER_REFUSE_HOLD_MS")) {
                std::uint64_t parsed{};
                const std::string_view text{env_hold};
                const auto res = std::from_chars(text.data(), text.data() + text.size(), parsed);
                if (res.ec == std::errc{} && res.ptr == text.data() + text.size() && parsed >= 1 && parsed <= 60000) {
                    refuse_hold = std::chrono::milliseconds{parsed};
                }
            }
        }
        bluetooth = std::make_unique<aa::helper::BluezBackend>(bus_address, std::chrono::steady_clock::now,
            state, fixture ? ::getuid() : 0, managed_fixture, refuse_hold);
        if (!bluetooth->available()) {
            const auto why = bluetooth->state_error();
            std::cerr << "system-helper: bluetooth unavailable: "
                      << (why.empty() ? "cannot reach the system bus" : "bond state rejected (" + why + "); refusing to start so bonds are not forgotten")
                      << '\n';
            return 1;
        }
    }
    aa::helper::BackendRouter backend{{.ap = ap ? *ap : unavailable,
        .bluetooth = bluetooth ? static_cast<aa::helper::Backend&>(*bluetooth) : unavailable}};
    auto service = fixture ? aa::helper::BusService::private_bus(argv[2], policy.value(), backend)
                           : aa::helper::BusService::system(policy.value(), backend);
    if (!service)
        return 1;
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
    while (!stopping) {
        if (!service.value().cycle())
            return 1;
    }
    return 0;
}
