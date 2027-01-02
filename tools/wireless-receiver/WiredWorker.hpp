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
#include <cstdlib>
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

#ifdef AA_MANAGED_QA
// A test shows the bench supervisor a device list of its own.
inline const std::filesystem::path kUsbDevices{
    std::getenv("AA_QA_USB_DEVICES") ? std::getenv("AA_QA_USB_DEVICES") : "/sys/bus/usb/devices"};
#else
inline const std::filesystem::path kUsbDevices{"/sys/bus/usb/devices"};
#endif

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
//
// `held` names the ports a worker still holds (#520). Their descriptors are
// not read: the kernel takes the device lock to answer serial, product and
// manufacturer, so the read would wait as long as a worker's USB reset does.
// A held port that is still there counts as the phone its worker was started
// for (phone 0: an enrolment probe, no candidate).
inline std::vector<WiredCandidate> find_wired_candidates(
    const std::vector<trust::ApprovedPhone>& phones,
    const std::optional<WiredCandidate>& last_candidate = {},
    const std::filesystem::path& usb_devices = kUsbDevices,
    const std::vector<WiredCandidate>& held = {}) {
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
        const auto holder = std::find_if(held.begin(), held.end(),
                                         [&](const auto& row) { return row.port == port; });
        if (holder != held.end()) {
            if (std::any_of(phones.begin(), phones.end(),
                            [&](const auto& phone) { return phone.phone_id == holder->phone; })) {
                found.push_back(*holder);
            }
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
    const std::filesystem::path& usb_devices = kUsbDevices) {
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
// occupies or a worker holds (`held`, as above). Whether the device is a phone
// at all is the probe's question.
inline std::vector<UnknownWired> find_unknown_wired(
    const std::vector<trust::ApprovedPhone>& phones,
    const std::filesystem::path& usb_devices = kUsbDevices,
    const std::vector<WiredCandidate>& held = {}) {
    const auto approved = find_wired_candidates(phones, {}, usb_devices, held);
    std::error_code error;
    std::vector<UnknownWired> found;
    for (std::filesystem::directory_iterator device{usb_devices, error}, end;
         !error && device != end; device.increment(error)) {
        const auto port = device->path().filename().string();
        if (port.find('-') == std::string::npos || port.find(':') != std::string::npos ||
            port.find_first_not_of("0123456789.-") != std::string::npos) {
            continue;
        }
        if (std::any_of(held.begin(), held.end(), [&](const auto& row) { return row.port == port; })) {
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

// One worker process at a time. stop() is bounded (#520): SIGKILL cannot end a
// worker inside a USB reset until the kernel returns, so such a worker is left
// exiting() and reaped by a later call. Until then its pid and its USB device
// are taken, and start() and start_probe() refuse.
class WiredWorker final {
public:
    static constexpr std::chrono::milliseconds kStopGrace{750};
    // An ordinary worker is gone within this after SIGKILL.
    static constexpr std::chrono::milliseconds kKillGrace{50};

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
                             int screen_lease = -1,
                             int audio_relay = -1) { // managed: the worker's end
        const bool managed_screen_gate = screen_lease >= 0;
        if (alive()) return false;
        close_handoff();
        int handoff[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff) != 0) {
            return false;
        }
        // Waits in the channel, so that it is the first thing the worker reads.
        if (audio_relay >= 0 && !tools::send_video_handoff_audio(handoff[0], audio_relay)) {
            ::close(handoff[0]);
            ::close(handoff[1]);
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
        // RuntimeSettings: --idr-recovery, --video-pacing, --video-delay-ms,
        // --driving-limits.
        arguments.insert(arguments.end(), runtime_arguments.begin(), runtime_arguments.end());
#ifdef AA_MANAGED_QA
        arguments.insert(arguments.begin() + 1, qa::argument());
#endif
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
                             // dup2 onto itself clears CLOEXEC only in this worker.
                             (!managed_screen_gate ||
                              ::posix_spawn_file_actions_adddup2(&actions, screen_lease, screen_lease) == 0) &&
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
            held_ = candidate;
            phone_focus_sent_ = true;
            screen_sent_ = managed_screen_gate ? 1 : 0;
            video_handoff_fd_ = handoff[0];
        } else {
            ::close(handoff[0]);
        }
        return started;
    }

    // Managed wired approval (#455): the enrolment probe. The worker switches
    // the phone on `port` to accessory mode, lets the store decide, returns the
    // phone to phone mode (#539) and exits; it never starts a session, opens
    // audio or video, or uses the bus. A refused identity arrives on fd 3.
    // `return_only`: only returns a phone already in accessory mode.
    [[nodiscard]] bool start_probe(const std::filesystem::path& executable, const std::string& port,
                                   const std::filesystem::path& store, bool return_only = false) {
        if (alive()) return false;
        close_handoff();
        int handoff[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, handoff) != 0) return false;
        std::vector<std::string> arguments{
            executable.string(), "--no-bus", "--managed-by", std::to_string(::getpid()),
            "--managed-enrol-probe", "--port", port, "--store", store.string()};
        if (return_only) arguments.emplace_back("--return-only");
#ifdef AA_MANAGED_QA
        arguments.insert(arguments.begin() + 1, qa::argument());
#endif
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
            held_ = {{}, port};
            video_handoff_fd_ = handoff[0];
        } else {
            ::close(handoff[0]);
        }
        return started;
    }

    // nullopt until the probe has been reaped. Once it has ended (or was never started):
    // the refused identity it reported, if any. The record is read before the
    // channel closes, so a worker that reported and exited is never missed.
    [[nodiscard]] std::optional<std::optional<trust::WiredIdentity>> poll_probe() {
        if (alive()) return std::nullopt;
        std::optional<trust::WiredIdentity> candidate;
        if (video_handoff_fd_ >= 0) candidate = tools::receive_enrol_candidate(video_handoff_fd_);
        close_handoff();
        return candidate;
    }

    // The same identity while the probe still returns the phone to phone mode
    // (#539). Never blocks. An identity read here is not reported again.
    [[nodiscard]] std::optional<trust::WiredIdentity> probe_candidate() const {
        return video_handoff_fd_ >= 0 ? tools::receive_enrol_candidate(video_handoff_fd_) : std::nullopt;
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
            // No proof of withdrawal. Stop the worker before replying: once
            // it has SIGKILL pending it sends nothing more, reaped or not.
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

    // Serving a phone. False once stop() was called, even if it is not reaped.
    [[nodiscard]] bool running() {
        if (!alive()) close_handoff();
        return pid_ > 0 && !stopping_;
    }

    // Stopped but not confirmed gone. Never blocks; reaps the worker once the
    // kernel lets it go.
    [[nodiscard]] bool exiting() { return alive() && stopping_; }

    // The port and phone of a worker that is not confirmed gone (phone 0: probe).
    [[nodiscard]] std::optional<WiredCandidate> held() {
        return alive() ? std::optional{held_} : std::nullopt;
    }

    // Blocking reap for synchronized tests without timed polling loops.
    [[nodiscard]] bool wait_exit() {
        if (pid_ <= 0) return true;
        int status = 0;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status, 0);
        } while (result < 0 && errno == EINTR);
        gone();
        close_handoff();
        return result > 0;
    }

    void request_idr() const {
        if (pid_ > 0 && !stopping_) (void)::kill(pid_, SIGUSR1);
    }

    // Apply now (#221): live insets for the running session (content, then
    // stable: top, bottom, left, right) and a forced focus-transition keyframe.
    [[nodiscard]] bool send_insets(const config::LiveInsetsRequest& request) const noexcept {
        return pid_ > 0 && tools::send_video_handoff_insets(video_handoff_fd_, tools::to_video_handoff_insets(request));
    }
    [[nodiscard]] bool force_keyframe() const noexcept {
        return pid_ > 0 && tools::send_video_handoff_keyframe(video_handoff_fd_);
    }

    // SIGTERM, then SIGKILL. Returns within kStopGrace + kKillGrace with the
    // wait status, or without one when the worker is still exiting() (or had
    // none to stop). Calling it again while it exits only polls.
    std::optional<int> stop() {
        using Clock = std::chrono::steady_clock;
        std::optional<int> status;
        const auto exited_by = [&](Clock::time_point until) {
            while (alive(&status)) {
                if (Clock::now() >= until) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            return true;
        };
        const bool poll_only = stopping_;
        const bool was_alive = alive(&status);
        close_handoff();
        if (!was_alive || poll_only) return status;
        stopping_ = true;
        (void)::kill(pid_, SIGTERM);
        if (exited_by(Clock::now() + kStopGrace)) return status;
        (void)::kill(pid_, SIGKILL);
        (void)exited_by(Clock::now() + kKillGrace);
        return status;
    }

private:
    // Polls the child and reaps it when it has ended. The handoff channel stays
    // open: poll_probe() still reads the record an ended probe left there.
    bool alive(std::optional<int>* exit_status = nullptr) {
        if (pid_ <= 0) return false;
        int status = 0;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == 0) return true;
        if (result == pid_ && exit_status != nullptr) *exit_status = status;
        gone();
        return false;
    }

    void gone() noexcept {
        pid_ = 0;
        stopping_ = false;
    }

    void close_handoff() noexcept {
        if (video_handoff_fd_ >= 0) {
            ::close(video_handoff_fd_);
            video_handoff_fd_ = -1;
        }
    }

    pid_t pid_{};
    bool stopping_{};
    WiredCandidate held_{};
    bool phone_focus_sent_{true};
    std::uint64_t screen_sent_{};
    int video_handoff_fd_{-1};
};

} // namespace aa::wireless_receiver
