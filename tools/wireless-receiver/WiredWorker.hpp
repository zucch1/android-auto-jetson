// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "../video_handoff.hpp"
#include "../video_profile_status.hpp"
#include "../wired_enrol_candidate.hpp"
#include <aa/config/Screen.hpp>

#include <aa/ipc/VideoSocket.hpp>
#include <aa/trust/Store.hpp>

#include <algorithm>
#include <array>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <optional>
#include <spawn.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace aa::wireless_receiver {

struct WiredCandidate final {
    core::PhoneId phone;
    std::string port;
};

inline std::string usb_attribute(const std::filesystem::path& device, const char* name) {
    std::ifstream file{device / name};
    std::string value;
    std::getline(file, value);
    return value;
}

// Discovery is read-only. A serial can find its phone on any port. The worker
// still performs the full AOA identity check with the current approved store.
// A phone already in accessory mode is matched on its enrolment port, on the
// port this supervisor last used for it, or on any port when its accessory
// identity is unique among the approved phones: after a supervisor restart the
// phone can still be in accessory mode on another port (#240 review P3-6).
// Candidates are ordered by phone id, then port.
inline std::vector<WiredCandidate> find_wired_candidates(
    const std::vector<trust::ApprovedPhone>& phones,
    const std::optional<WiredCandidate>& last_candidate = {},
    const std::filesystem::path& usb_devices = "/sys/bus/usb/devices") {
    const auto accessory_unique = [&](const trust::WiredIdentity& wired) {
        if (wired.aoa_serial.empty()) return false;
        return std::count_if(phones.begin(), phones.end(), [&](const auto& other) {
                   const auto* identity = std::get_if<trust::WiredIdentity>(&other.identity);
                   return identity && identity->aoa_serial == wired.aoa_serial &&
                          identity->aoa_model == wired.aoa_model &&
                          identity->aoa_manufacturer == wired.aoa_manufacturer;
               }) == 1;
    };
    std::error_code error;
    std::vector<WiredCandidate> found;
    for (std::filesystem::directory_iterator device{usb_devices, error}, end;
         !error && device != end; device.increment(error)) {
        const auto port = device->path().filename().string();
        if (port.find('-') == std::string::npos || port.find(':') != std::string::npos ||
            port.find_first_not_of("0123456789.-") != std::string::npos) {
            continue;
        }
        const auto serial = usb_attribute(device->path(), "serial");
        if (serial.empty()) continue;
        const auto vendor = usb_attribute(device->path(), "idVendor");
        const auto product = usb_attribute(device->path(), "idProduct");
        for (const auto& phone : phones) {
            const auto* wired = std::get_if<trust::WiredIdentity>(&phone.identity);
            if (!wired || wired->usb_serial.empty()) continue;
            const bool native = serial == wired->usb_serial &&
                                vendor == wired->usb_vendor_id && product == wired->usb_product_id;
            const bool known_port = port == wired->port_context ||
                                    (last_candidate && last_candidate->phone == phone.phone_id &&
                                     last_candidate->port == port);
            const bool accessory = vendor == "18d1" && (product == "2d00" || product == "2d01") &&
                                   serial == wired->aoa_serial &&
                                   (known_port || accessory_unique(*wired)) &&
                                   usb_attribute(device->path(), "product") == wired->aoa_model &&
                                   usb_attribute(device->path(), "manufacturer") == wired->aoa_manufacturer;
            if (native || accessory) found.push_back(WiredCandidate{phone.phone_id, port});
        }
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return a.phone.value != b.phone.value ? a.phone.value < b.phone.value : a.port < b.port;
    });
    return found;
}

inline std::optional<WiredCandidate> find_wired_candidate(
    const std::vector<trust::ApprovedPhone>& phones,
    const std::optional<WiredCandidate>& last_candidate = {},
    const std::filesystem::path& usb_devices = "/sys/bus/usb/devices") {
    auto found = find_wired_candidates(phones, last_candidate, usb_devices);
    if (found.empty()) return std::nullopt;
    return found.front();
}

// Managed wired approval (#455): a USB device on a numeric port that matches no
// approved phone. `fingerprint` (vendor:product:serial) is raw identity
// material: it stays in the supervisor's memory, used only to tell whether the
// same device is still attached, and is never logged or sent anywhere.
struct UnknownWired final {
    std::string port;
    std::string fingerprint;
    friend bool operator==(const UnknownWired&, const UnknownWired&) = default;
};

inline std::string usb_fingerprint(std::string_view vendor, std::string_view product, std::string_view serial) {
    return std::string{vendor} + ':' + std::string{product} + ':' + std::string{serial};
}

// Read-only. Hubs and devices without a serial are skipped (a serial-less phone
// can never be approved by this flow), and so is every port an approved phone
// occupies. Whether the device is a phone at all is the probe's question.
inline std::vector<UnknownWired> find_unknown_wired(
    const std::vector<trust::ApprovedPhone>& phones,
    const std::filesystem::path& usb_devices = "/sys/bus/usb/devices") {
    const auto approved = find_wired_candidates(phones, {}, usb_devices);
    std::error_code error;
    std::vector<UnknownWired> found;
    for (std::filesystem::directory_iterator device{usb_devices, error}, end;
         !error && device != end; device.increment(error)) {
        const auto port = device->path().filename().string();
        if (port.find('-') == std::string::npos || port.find(':') != std::string::npos ||
            port.find_first_not_of("0123456789.-") != std::string::npos) {
            continue;
        }
        if (usb_attribute(device->path(), "bDeviceClass") == "09") continue;
        const auto serial = usb_attribute(device->path(), "serial");
        if (serial.empty()) continue;
        if (std::any_of(approved.begin(), approved.end(), [&](const auto& row) { return row.port == port; })) {
            continue;
        }
        found.push_back({port, usb_fingerprint(usb_attribute(device->path(), "idVendor"),
                                               usb_attribute(device->path(), "idProduct"), serial)});
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.port < b.port; });
    return found;
}

// The worker advertises exactly this screen: the supervisor's operator flags
// combined with the consumer's display description and content margins, in
// the first profile's pixels. The worker re-validates it against its offer.
inline void append_screen_arguments(std::vector<std::string>& arguments, const config::Screen& screen) {
    const auto add = [&](std::string_view field, std::uint32_t value) {
        arguments.push_back("--screen-" + std::string{field});
        arguments.push_back(std::to_string(value));
    };
    const auto add_optional = [&](std::string_view field, const std::optional<std::uint32_t>& value) {
        if (value) add(field, *value);
    };
    const auto add_insets = [&](std::string_view prefix, const std::optional<config::ScreenInsets>& insets) {
        if (!insets) return;
        add(std::string{prefix} + "-top", insets->top);
        add(std::string{prefix} + "-bottom", insets->bottom);
        add(std::string{prefix} + "-left", insets->left);
        add(std::string{prefix} + "-right", insets->right);
    };
    if (!config::experimental_screen_field(screen).empty()) {
        arguments.emplace_back("--screen-experimental-geometry");
    }
    if (screen.density != config::Screen{}.density) add("density", screen.density);
    add_optional("real-density", screen.real_density);
    add_optional("pixel-aspect-ratio-e4", screen.pixel_aspect_ratio_e4);
    add_optional("decoder-additional-depth", screen.decoder_additional_depth);
    add_optional("width-margin", screen.width_margin);
    add_optional("height-margin", screen.height_margin);
    add_optional("theme", screen.theme);
    add_insets("margins", screen.margins);
    add_insets("content-insets", screen.content_insets);
    add_insets("stable-content-insets", screen.stable_content_insets);
}

// The managed worker's link-loss window (#245). Standalone wired keeps 30 s;
// under the supervisor a phone still plugged in gets a fresh worker within the
// arbiter's backoff anyway, and an unplugged phone should hand over to
// wireless in seconds, not after 30 s. 5 s still covers an AOA re-enumeration.
inline constexpr std::chrono::milliseconds kManagedWiredReconnect{5'000};

class WiredWorker final {
public:
    WiredWorker() = default;
    WiredWorker(const WiredWorker&) = delete;
    WiredWorker& operator=(const WiredWorker&) = delete;
    ~WiredWorker() { stop(); }

    // Spawns the managed wired worker with:
    //   fd 3: supervisor -> worker video handoff AF_UNIX SOCK_SEQPACKET channel
    //   fd 4: inherited input listener
    // The supervisor remains the sole acceptor on video.sock so the worker
    // never owns the consumer connection or closes it on startup failure.
    [[nodiscard]] bool start(const std::filesystem::path& executable,
                             const WiredCandidate& candidate,
                             const std::filesystem::path& store,
                             int input,
                             const std::vector<protocol::VideoProfile>& profiles = config::default_video_profiles(),
                             const config::Screen& screen = {},
                             bool night = false,
                             const std::vector<std::string>& runtime_arguments = {},
                             bool managed_screen_gate = false) {
        if (pid_ > 0) return false;
        int handoff[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff) != 0) {
            return false;
        }
        std::vector<std::string> arguments{
            executable.string(), "--no-bus", "--managed-by", std::to_string(::getpid()),
            "--port", candidate.port, "--managed-phone-id", std::to_string(candidate.phone.value),
            "--store", store.string(), "--require-video-consumer",
            "--reconnect-ms", std::to_string(kManagedWiredReconnect.count())};
        if (managed_screen_gate) arguments.emplace_back("--managed-screen-gate");
        std::string offer;
        for (const auto& profile : profiles) {
            if (!offer.empty()) offer += ',';
            offer += config::video_profile_name(profile);
        }
        arguments.insert(arguments.end(), {"--video-profiles", std::move(offer), "--exact-video-profiles"});
        append_screen_arguments(arguments, screen);
        // The consumer's day/night choice (#221): the worker's first
        // night-mode report (the worker defaults to day). Later changes go
        // over the handoff channel.
        if (night) arguments.insert(arguments.end(), {"--night-mode", "night"});
        // The consumer's wired runtime settings (#221, 1.11.0), validated by
        // RuntimeSettings: --idr-recovery, --video-pacing, --video-delay-ms.
        arguments.insert(arguments.end(), runtime_arguments.begin(), runtime_arguments.end());
        std::vector<char*> argv;
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);

        // The worker installs its handler before unblocking SIGUSR1. A
        // request sent during startup cannot terminate it via the default action.
        posix_spawnattr_t attributes;
        if (::posix_spawnattr_init(&attributes) != 0) {
            ::close(handoff[0]);
            ::close(handoff[1]);
            return false;
        }
        const int handoff_source = ::fcntl(handoff[1], F_DUPFD_CLOEXEC, 5);
        const int input_source = ::fcntl(input, F_DUPFD_CLOEXEC, 5);
        posix_spawn_file_actions_t actions;
        const bool actions_ready = ::posix_spawn_file_actions_init(&actions) == 0;
        sigset_t mask;
        ::sigemptyset(&mask);
        ::sigaddset(&mask, SIGUSR1);
        pid_t child{};
        const bool started = actions_ready && handoff_source >= 0 && input_source >= 0 &&
                             ::posix_spawn_file_actions_adddup2(&actions, handoff_source, 3) == 0 &&
                             ::posix_spawn_file_actions_adddup2(&actions, input_source, 4) == 0 &&
                             ::posix_spawnattr_setsigmask(&attributes, &mask) == 0 &&
                             ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK) == 0 &&
                             ::posix_spawn(&child, executable.c_str(), &actions, &attributes,
                                           argv.data(), environ) == 0;
        if (actions_ready) ::posix_spawn_file_actions_destroy(&actions);
        if (handoff_source >= 0) ::close(handoff_source);
        if (input_source >= 0) ::close(input_source);
        ::close(handoff[1]);
        ::posix_spawnattr_destroy(&attributes);
        if (started) {
            pid_ = child;
            phone_focus_sent_ = true;
            screen_sent_ = managed_screen_gate ? 1 : 0;
            video_handoff_fd_ = handoff[0];
        } else {
            ::close(handoff[0]);
        }
        return started;
    }

    // Managed wired approval (#455): the enrolment probe. The worker switches
    // the phone on `port` to accessory mode, lets the store decide and exits;
    // it never starts a session, opens audio or video, or uses the bus. A
    // refused identity arrives on fd 3 (receive_candidate).
    [[nodiscard]] bool start_probe(const std::filesystem::path& executable, const std::string& port,
                                   const std::filesystem::path& store) {
        if (pid_ > 0) return false;
        int handoff[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff) != 0) return false;
        std::vector<std::string> arguments{
            executable.string(), "--no-bus", "--managed-by", std::to_string(::getpid()),
            "--managed-enrol-probe", "--port", port, "--store", store.string()};
        std::vector<char*> argv;
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        const int handoff_source = ::fcntl(handoff[1], F_DUPFD_CLOEXEC, 5);
        posix_spawn_file_actions_t actions;
        const bool actions_ready = ::posix_spawn_file_actions_init(&actions) == 0;
        pid_t child{};
        const bool started = actions_ready && handoff_source >= 0 &&
                             ::posix_spawn_file_actions_adddup2(&actions, handoff_source, 3) == 0 &&
                             ::posix_spawn(&child, executable.c_str(), &actions, nullptr, argv.data(),
                                           environ) == 0;
        if (actions_ready) ::posix_spawn_file_actions_destroy(&actions);
        if (handoff_source >= 0) ::close(handoff_source);
        ::close(handoff[1]);
        if (started) {
            pid_ = child;
            video_handoff_fd_ = handoff[0];
        } else {
            ::close(handoff[0]);
        }
        return started;
    }

    // nullopt while the probe runs. Once it has ended (or was never started):
    // the refused identity it reported, if any. The record is read before the
    // channel closes, so a worker that reported and exited is never missed.
    [[nodiscard]] std::optional<std::optional<trust::WiredIdentity>> poll_probe() {
        if (pid_ > 0) {
            int status = 0;
            pid_t result;
            do {
                result = ::waitpid(pid_, &status, WNOHANG);
            } while (result < 0 && errno == EINTR);
            if (result == 0) return std::nullopt;
            pid_ = 0;
        }
        std::optional<trust::WiredIdentity> candidate;
        if (video_handoff_fd_ >= 0) candidate = tools::receive_enrol_candidate(video_handoff_fd_);
        close_handoff();
        return candidate;
    }

    [[nodiscard]] bool send_video_client(int client_fd, int state_fd,
                                         const ipc::NegotiatedLimits& limits) const noexcept {
        if (pid_ <= 0 || video_handoff_fd_ < 0) return false;
        return tools::send_video_handoff_install(video_handoff_fd_, client_fd, state_fd, limits);
    }

    [[nodiscard]] bool send_location(bool provider, const std::optional<core::Location>& fix) const noexcept {
        return pid_ > 0 && tools::send_location(video_handoff_fd_, provider, fix);
    }

    void clear_location(bool withdraw) {
        if (running() && !tools::clear_worker_location(video_handoff_fd_, withdraw)) {
            // No proof of withdrawal. Reap the worker before replying.
            stop();
        }
    }

    // Live day/night for the running worker's phone session (#221).
    [[nodiscard]] bool sync_navigation_focus(bool phone) noexcept {
        if (phone_focus_sent_ == phone) return true;
        if (!tools::send_navigation_focus(video_handoff_fd_, phone)) return false;
        phone_focus_sent_ = phone;
        return true;
    }

    [[nodiscard]] bool sync_screen(std::uint64_t generation, std::uint64_t open_token = 0) noexcept {
        return pid_ > 0 &&
               tools::sync_wired_screen(video_handoff_fd_, generation, screen_sent_, open_token);
    }

    [[nodiscard]] bool send_night_mode(bool night) const noexcept {
        if (pid_ <= 0 || video_handoff_fd_ < 0) return false;
        return tools::send_video_handoff_night_mode(video_handoff_fd_, night);
    }

    // Live IDR recovery strategy for the running worker (#221, 1.11.0).
    [[nodiscard]] bool send_idr_recovery(ipc::IdrRecoveryStrategy strategy) const noexcept {
        if (pid_ <= 0 || video_handoff_fd_ < 0) return false;
        return tools::send_video_handoff_idr_recovery(video_handoff_fd_, strategy);
    }

    [[nodiscard]] std::string receive_profile_status() const {
        return tools::receive_video_profile_status(video_handoff_fd_);
    }

    [[nodiscard]] bool clear_video_client() const noexcept {
        if (pid_ <= 0 || video_handoff_fd_ < 0) return false;
        return tools::send_video_handoff_clear(video_handoff_fd_);
    }

    bool running() {
        return running(nullptr);
    }

    // Blocking reap for synchronized tests without timed polling loops.
    [[nodiscard]] bool wait_exit() {
        if (pid_ <= 0) return true;
        int status = 0;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status, 0);
        } while (result < 0 && errno == EINTR);
        pid_ = 0;
        close_handoff();
        return result > 0;
    }

    void request_idr() const {
        if (pid_ > 0) (void)::kill(pid_, SIGUSR1);
    }

    // Apply now (#221): live insets for the running session (content, then
    // stable: top, bottom, left, right) and a forced focus-transition keyframe.
    [[nodiscard]] bool send_insets(const config::LiveInsetsRequest& request) const noexcept {
        return pid_ > 0 && tools::send_video_handoff_insets(video_handoff_fd_, tools::to_video_handoff_insets(request));
    }
    [[nodiscard]] bool force_keyframe() const noexcept {
        return pid_ > 0 && tools::send_video_handoff_keyframe(video_handoff_fd_);
    }

    std::optional<int> stop() {
        std::optional<int> status;
        if (!running(&status)) {
            close_handoff();
            return status;
        }
        close_handoff();
        (void)::kill(pid_, SIGTERM);
        using namespace std::chrono_literals;
        const auto until = std::chrono::steady_clock::now() + 750ms;
        while (running(&status) && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(10ms);
        }
        if (pid_ > 0) {
            (void)::kill(pid_, SIGKILL);
            int forced_status = 0;
            pid_t result;
            do {
                result = ::waitpid(pid_, &forced_status, 0);
            } while (result < 0 && errno == EINTR);
            if (result == pid_) status = forced_status;
            pid_ = 0;
        }
        return status;
    }

private:
    bool running(std::optional<int>* exit_status) {
        if (pid_ <= 0) return false;
        int status = 0;
        const auto result = ::waitpid(pid_, &status, WNOHANG);
        if (result == pid_ && exit_status != nullptr) *exit_status = status;
        if (result == pid_ || (result < 0 && errno == ECHILD)) {
            pid_ = 0;
            close_handoff();
        }
        return pid_ > 0;
    }

    void close_handoff() noexcept {
        if (video_handoff_fd_ >= 0) {
            ::close(video_handoff_fd_);
            video_handoff_fd_ = -1;
        }
    }

    pid_t pid_{};
    bool phone_focus_sent_{true};
    std::uint64_t screen_sent_{};
    int video_handoff_fd_{-1};
};

} // namespace aa::wireless_receiver
