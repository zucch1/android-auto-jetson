// SPDX-License-Identifier: GPL-3.0-or-later
// Fake libusb-1.0 runtime for task-28 tests (pre-merge fix round). Built as
// libusb-1.0.so.0 and loaded through the adapter's real dlopen path
// (LD_LIBRARY_PATH on the test process), so the production LibusbWorld code -
// not a mock of it - runs against a scriptable device. Pure test harness: it
// never ships, and no production source depends on it.
//
// Scenario driver (env, read per call so one process can switch per test):
//   AA_FAKE_LIBUSB_SCENARIO  absent (default) | happy | stall |
//                            claim-fail-pre | claim-fail-always | replacement |
//                            stuck-accessory | recovery-swap
//                            unknown-accessory | persistent-accessory | reset-fails
//                            unsupported-accessory | delayed-accessory
//                            debounced-accessory-N | vanishes-on-reset
//   AA_FAKE_LIBUSB_LOG       call-log file path (appended), one call per line
//
// Device model: one device on port path "1-2.1" (bus 1). Phone mode is
// 04e8:6860 with fixed strings; the AOA START control request re-enumerates it
// as accessory 18d1:2d00 whose strings echo the SEND_STRING slots (as real AOA
// accessory mode does). "replacement" is a non-matching gadget (1234:5678)
// that must never be touched by a phone-id selector. "stuck-accessory" starts
// the device already in accessory mode; a software reset returns it to phone
// mode (the scenario then becomes "happy"). "debounced-accessory-N" ignores N
// resets first, as a phone does just after entering accessory mode (#505).
// "vanishes-on-reset" leaves the port empty. "recovery-swap" shows the
// accessory-mode device only to the FIRST libusb session (the probe's recovery
// observation) and becomes a replacement gadget afterwards - the probe's
// recovery reset must never touch it. Each libusb session is a fresh dlopen,
// so cross-session device transitions are encoded by REWRITING
// AA_FAKE_LIBUSB_SCENARIO (process environment, survives dlclose) instead of
// C++ globals, which would be destroyed with the library.

#include "../../src/transport/usb_adapter/LibusbAbi.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>

namespace {

namespace ua = aa::transport::usb_adapter;

enum class Mode { phone, accessory };

Mode g_mode = Mode::phone;
std::size_t g_bulk_read_offset = 0;
int g_enumerations_until_present = 0;
int g_open_failures_remaining = 0;
char g_slots[6][256] = {};
std::mutex g_mutex;

struct FakeDevice final {
    int unused;
};
FakeDevice g_device_storage;
struct FakeHandle final {
    int unused;
};

[[nodiscard]] const char *scenario_text() {
    const char *value = ::getenv("AA_FAKE_LIBUSB_SCENARIO");
    return value == nullptr ? "" : value;
}

enum class Scenario {
    absent,
    happy,
    stall,
    partial_timeout,
    bulk_io_error,
    claim_fail_pre,
    claim_fail_always,
    replacement,
    stuck_accessory,
    reset_transient_open_error,
    unknown_accessory,
    persistent_accessory,
    persistent_accessory_new_address,
    reset_fails,
    unsupported_accessory,
    delayed_accessory,
    debounced_accessory,
    vanishes_on_reset,
    accessory_ready,
    recovery_swap
};

constexpr std::string_view kDebounced = "debounced-accessory-";

[[nodiscard]] Scenario scenario() {
    const std::string text{scenario_text()};
    if (text == "happy") {
        return Scenario::happy;
    }
    if (text == "stall") {
        return Scenario::stall;
    }
    if (text == "partial-timeout") {
        return Scenario::partial_timeout;
    }
    if (text == "bulk-io-error") {
        return Scenario::bulk_io_error;
    }
    if (text == "claim-fail-pre") {
        return Scenario::claim_fail_pre;
    }
    if (text == "claim-fail-always") {
        return Scenario::claim_fail_always;
    }
    if (text == "replacement") {
        return Scenario::replacement;
    }
    if (text == "stuck-accessory") {
        return Scenario::stuck_accessory;
    }
    if (text == "reset-transient-open-error") {
        return Scenario::reset_transient_open_error;
    }
    if (text == "unknown-accessory") {
        return Scenario::unknown_accessory;
    }
    if (text == "persistent-accessory") {
        return Scenario::persistent_accessory;
    }
    if (text == "persistent-accessory-new-address") {
        return Scenario::persistent_accessory_new_address;
    }
    if (text == "reset-fails") {
        return Scenario::reset_fails;
    }
    if (text == "unsupported-accessory") {
        return Scenario::unsupported_accessory;
    }
    if (text == "delayed-accessory") {
        return Scenario::delayed_accessory;
    }
    if (text.starts_with(kDebounced)) {
        return Scenario::debounced_accessory;
    }
    if (text == "vanishes-on-reset") {
        return Scenario::vanishes_on_reset;
    }
    if (text == "accessory-ready") {
        return Scenario::accessory_ready;
    }
    if (text == "recovery-swap") {
        return Scenario::recovery_swap;
    }
    return Scenario::absent;
}

void log_line(const char *line) {
    const char *path = ::getenv("AA_FAKE_LIBUSB_LOG");
    if (path == nullptr || *path == '\0') {
        return;
    }
    std::FILE *out = std::fopen(path, "a");
    if (out == nullptr) {
        return;
    }
    std::fputs(line, out);
    std::fputc('\n', out);
    std::fclose(out);
}

void become_scenario(const char *text) { ::setenv("AA_FAKE_LIBUSB_SCENARIO", text, 1); }

void log_control(std::uint8_t request, std::uint16_t index) {
    char line[64] = {};
    std::snprintf(line, sizeof(line), "libusb_control_transfer:%u:%u",
                  static_cast<unsigned>(request), static_cast<unsigned>(index));
    log_line(line);
}

void log_bulk(std::uint8_t endpoint, unsigned timeout_ms) {
    char line[64] = {};
    std::snprintf(line, sizeof(line), "libusb_bulk_transfer:%02x:%u",
                  static_cast<unsigned>(endpoint), timeout_ms);
    log_line(line);
}

// ABI-identical strong scalar types for libusb_control_transfer's parameters.
// The libusb C signature puts mutually convertible scalars side by side
// (bmRequestType/bRequest, wValue/wIndex, wLength/timeout); distinct enum
// types keep the exact ABI layout while making a parameter swap a type error
// (bugprone-easily-swappable-parameters).
enum class BmRequestType : std::uint8_t {};
enum class BRequest : std::uint8_t {};
enum class WValue : std::uint16_t {};
enum class WIndex : std::uint16_t {};
enum class WLength : std::uint16_t {};
enum class TimeoutMs : unsigned {};

// A valid AAP bulk reply frame (channel 0, bulk/specific/plain, 6-byte
// VersionResponse-shaped payload) so probe receive() completes immediately.
constexpr std::uint8_t kReplyFrame[] = {0x00, 0x03, 0x00, 0x06, 0x00, 0x02, 0x00, 0x01, 0x00, 0x06};

[[nodiscard]] bool claim_refused(const Mode mode) {
    switch (scenario()) {
    case Scenario::claim_fail_always:
        return true;
    case Scenario::claim_fail_pre:
        return mode == Mode::phone;
    default:
        return false;
    }
}

// Only the pre-switch refusal scenario reports a bound kernel driver, so the
// detach failure path is exercised there while claim-fail-always exercises the
// claim_interface failure directly.
[[nodiscard]] bool kernel_driver_bound(const Mode mode) {
    return scenario() == Scenario::claim_fail_pre && mode == Mode::phone;
}

// Typed control-transfer implementation. The strong-enum parameters keep the
// ABI layout identical to libusb's C signature while making a parameter swap a
// type error (bugprone-easily-swappable-parameters); the C-ABI export below is
// a thin, ABI-exact wrapper that forwards here.
int control_transfer_typed(ua::LibusbDeviceHandle *handle, BmRequestType bm_request_type,
                           BRequest b_request, WValue w_value, WIndex w_index, std::uint8_t *data,
                           WLength w_length, TimeoutMs timeout_ms) {
    const auto request_type = static_cast<std::uint8_t>(bm_request_type);
    const auto request = static_cast<std::uint8_t>(b_request);
    const auto value = static_cast<std::uint16_t>(w_value);
    const auto index = static_cast<std::uint16_t>(w_index);
    const auto length = static_cast<std::uint16_t>(w_length);
    const unsigned timeout = static_cast<unsigned>(timeout_ms);
    (void)handle;
    (void)value;
    (void)timeout;
    log_control(request, index);
    std::lock_guard lock(g_mutex);
    if (scenario() == Scenario::replacement || scenario() == Scenario::absent) {
        return ua::kLibusbErrorNotFound;
    }
    if (request_type == (ua::kUsbTypeVendor | ua::kUsbEndpointIn) && request == 51) {
        if (length < 2) {
            return ua::kLibusbErrorIo;
        }
        data[0] = 0x02;
        data[1] = 0x00;
        return 2;
    }
    if (request_type == ua::kUsbTypeVendor && request == 52) {
        if (index < 6) {
            std::size_t count = static_cast<std::size_t>(length) < 255
                                    ? static_cast<std::size_t>(length)
                                    : std::size_t{255};
            while (count > 0 && data[count - 1] == 0) {
                --count;
            }
            std::memcpy(g_slots[index], data, count);
            g_slots[index][count] = '\0';
        }
        return static_cast<int>(length);
    }
    if (request_type == ua::kUsbTypeVendor && request == 53) {
        g_mode = Mode::accessory;
        if (scenario() == Scenario::delayed_accessory) {
            g_enumerations_until_present = 5;
            become_scenario("accessory-ready");
        }
        return 0;
    }
    return ua::kLibusbErrorNotFound;
}

} // namespace

extern "C" {

int libusb_init(ua::LibusbContext **ctx) {
    std::lock_guard lock(g_mutex);
    log_line("libusb_init");
    const auto current = scenario();
    g_mode = (current == Scenario::stuck_accessory ||
              current == Scenario::reset_transient_open_error ||
              current == Scenario::unknown_accessory ||
              current == Scenario::persistent_accessory ||
              current == Scenario::persistent_accessory_new_address ||
              current == Scenario::debounced_accessory ||
              current == Scenario::vanishes_on_reset ||
              current == Scenario::reset_fails || current == Scenario::unsupported_accessory ||
              current == Scenario::accessory_ready || current == Scenario::recovery_swap)
                 ? Mode::accessory
                 : Mode::phone;
    std::memset(g_slots, 0, sizeof(g_slots));
    if (g_mode == Mode::accessory) {
        std::strcpy(g_slots[0], "Android");
        std::strcpy(g_slots[1], "Android Auto");
        std::strcpy(g_slots[5], "HU-AAAAAA001");
    }
    g_bulk_read_offset = 0;
    g_enumerations_until_present = 0;
    g_open_failures_remaining = 0;
    *ctx = reinterpret_cast<ua::LibusbContext *>(&g_device_storage);
    return ua::kLibusbSuccess;
}

void libusb_exit(ua::LibusbContext *ctx) {
    (void)ctx;
    log_line("libusb_exit");
    if (scenario() == Scenario::recovery_swap) {
        become_scenario("replacement");
    }
}

std::ptrdiff_t libusb_get_device_list(ua::LibusbContext *ctx, ua::LibusbDevice ***list) {
    (void)ctx;
    std::lock_guard lock(g_mutex);
    log_line("libusb_get_device_list");
    if (scenario() == Scenario::absent || g_enumerations_until_present > 0) {
        g_enumerations_until_present = std::max(0, g_enumerations_until_present - 1);
        *list = static_cast<ua::LibusbDevice **>(std::calloc(1, sizeof(ua::LibusbDevice *)));
        return 0;
    }
    auto **entries = static_cast<ua::LibusbDevice **>(std::calloc(2, sizeof(ua::LibusbDevice *)));
    entries[0] = reinterpret_cast<ua::LibusbDevice *>(&g_device_storage);
    entries[1] = nullptr;
    *list = entries;
    return 1;
}

void libusb_free_device_list(ua::LibusbDevice **list, int unref_devices) {
    (void)unref_devices;
    std::free(list);
}

int libusb_get_device_descriptor(ua::LibusbDevice *dev, ua::LibusbDeviceDescriptor *desc) {
    (void)dev;
    std::lock_guard lock(g_mutex);
    *desc = ua::LibusbDeviceDescriptor{};
    desc->bLength = 18;
    desc->bDescriptorType = 1;
    desc->bMaxPacketSize0 = 64;
    desc->iManufacturer = 1;
    desc->iProduct = 2;
    desc->iSerialNumber = 3;
    if (scenario() == Scenario::replacement) {
        desc->idVendor = 0x1234;
        desc->idProduct = 0x5678;
    } else if (g_mode == Mode::accessory) {
        desc->idVendor = 0x18D1;
        desc->idProduct = scenario() == Scenario::unsupported_accessory ? 0x2D02 : 0x2D00;
    } else {
        desc->idVendor = 0x04E8;
        desc->idProduct = 0x6860;
    }
    return ua::kLibusbSuccess;
}

std::uint8_t libusb_get_bus_number(ua::LibusbDevice *dev) {
    (void)dev;
    return 1;
}

std::uint8_t libusb_get_device_address(ua::LibusbDevice *dev) {
    (void)dev;
    return scenario() == Scenario::persistent_accessory_new_address ? 8 : 7;
}

int libusb_get_port_numbers(ua::LibusbDevice *dev, std::uint8_t *ports, int ports_length) {
    (void)dev;
    if (ports_length < 2) {
        return ua::kLibusbErrorIo;
    }
    const char *port = ::getenv("AA_FAKE_LIBUSB_PORT"); // 1-2.<port>, 1 by default
    ports[0] = 2;
    ports[1] = static_cast<std::uint8_t>(port == nullptr ? 1 : std::atoi(port));
    return 2;
}

int libusb_open(ua::LibusbDevice *dev, ua::LibusbDeviceHandle **handle) {
    (void)dev;
    log_line("libusb_open");
    // Asks this process to stop during its n-th open, just before a reset. The
    // count is kept in the variable: each session loads this library anew.
    if (const char *left = ::getenv("AA_FAKE_LIBUSB_SIGTERM_ON_OPEN")) {
        const int opens = std::atoi(left) - 1;
        if (opens == 0) (void)::raise(SIGTERM);
        (void)::setenv("AA_FAKE_LIBUSB_SIGTERM_ON_OPEN", std::to_string(opens).c_str(), 1);
    }
    std::lock_guard lock(g_mutex);
    if (g_open_failures_remaining > 0) {
        --g_open_failures_remaining;
        return ua::kLibusbErrorAccess;
    }
    *handle = reinterpret_cast<ua::LibusbDeviceHandle *>(std::malloc(sizeof(FakeHandle)));
    return ua::kLibusbSuccess;
}

void libusb_close(ua::LibusbDeviceHandle *handle) {
    log_line("libusb_close");
    std::free(handle);
}

int libusb_get_string_descriptor_ascii(ua::LibusbDeviceHandle *handle, std::uint8_t index,
                                       std::uint8_t *data, int length) {
    (void)handle;
    std::lock_guard lock(g_mutex);
    const char *text = "";
    if (scenario() == Scenario::replacement) {
        switch (index) {
        case 1:
            text = "ACME";
            break;
        case 2:
            text = "Gadget";
            break;
        case 3:
            text = "REPLACEMENT-001";
            break;
        default:
            break;
        }
    } else if (g_mode == Mode::accessory) {
        switch (index) {
        case 1:
            text = g_slots[0];
            break;
        case 2:
            text = g_slots[1];
            break;
        case 3:
            text = g_slots[5];
            break;
        default:
            break;
        }
    } else {
        switch (index) {
        case 1:
            text = "SAMSUNG";
            break;
        case 2:
            text = "SAMSUNG_Android";
            break;
        case 3:
            text =
                scenario() == Scenario::unknown_accessory ? "TEST-SERIAL-OTHER" : "TEST-SERIAL-001";
            break;
        default:
            break;
        }
    }
    const std::size_t size = std::strlen(text);
    if (size == 0 || length <= 0) {
        return ua::kLibusbErrorNotFound;
    }
    std::size_t count = size;
    if (count > static_cast<std::size_t>(length)) {
        count = static_cast<std::size_t>(length);
    }
    std::memcpy(data, text, count);
    return static_cast<int>(count);
}

int libusb_kernel_driver_active(ua::LibusbDeviceHandle *handle, int interface_number) {
    (void)handle;
    (void)interface_number;
    std::lock_guard lock(g_mutex);
    return kernel_driver_bound(g_mode) ? 1 : 0;
}

int libusb_detach_kernel_driver(ua::LibusbDeviceHandle *handle, int interface_number) {
    (void)handle;
    (void)interface_number;
    log_line("libusb_detach_kernel_driver");
    std::lock_guard lock(g_mutex);
    return claim_refused(g_mode) ? ua::kLibusbErrorAccess : ua::kLibusbSuccess;
}

int libusb_claim_interface(ua::LibusbDeviceHandle *handle, int interface_number) {
    (void)handle;
    (void)interface_number;
    log_line("libusb_claim_interface");
    std::lock_guard lock(g_mutex);
    return claim_refused(g_mode) ? ua::kLibusbErrorAccess : ua::kLibusbSuccess;
}

int libusb_release_interface(ua::LibusbDeviceHandle *handle, int interface_number) {
    (void)handle;
    (void)interface_number;
    log_line("libusb_release_interface");
    return ua::kLibusbSuccess;
}

// ABI-exact export (fix round P2-2): this symbol is dlsym'd into
// LibusbApi::control_transfer and called THROUGH that function pointer, so the
// signature must match LibusbAbi.hpp EXACTLY (std::uint8_t params) - a C++
// function-type mismatch there is UB on every indirect call. The swap-proof
// strong typing lives in control_transfer_typed above.
int libusb_control_transfer(ua::LibusbDeviceHandle *handle, std::uint8_t request_type,
                            std::uint8_t request, std::uint16_t value, std::uint16_t index,
                            std::uint8_t *data, std::uint16_t length, unsigned timeout_ms) {
    if (request_type == 0x80 && request == 6 && (value >> 8U) == 3) {
        log_control(request, index);
        if (value == 0x0300 && length >= 4) {
            data[0] = 4;
            data[1] = 3;
            data[2] = 0x09;
            data[3] = 0x04;
            return 4;
        }
        if (length < 2 || index != 0x0409) {
            return ua::kLibusbErrorIo;
        }
        std::array<std::uint8_t, 126> text{};
        const int count = libusb_get_string_descriptor_ascii(
            handle, static_cast<std::uint8_t>(value & 0xFFU), text.data(),
            static_cast<int>(text.size()));
        if (count < 0) {
            return count;
        }
        const int characters = std::min(count, (static_cast<int>(length) - 2) / 2);
        data[0] = static_cast<std::uint8_t>(2 + characters * 2);
        data[1] = 3;
        for (int at = 0; at < characters; ++at) {
            data[2 + at * 2] = text[static_cast<std::size_t>(at)];
            data[3 + at * 2] = 0;
        }
        return data[0];
    }
    return control_transfer_typed(handle, BmRequestType{request_type}, BRequest{request},
                                  WValue{value}, WIndex{index}, data, WLength{length},
                                  TimeoutMs{timeout_ms});
}

// Compile-time ABI assignability: the exported symbol IS the exact function
// type LibusbAbi.hpp resolves and calls through.
static_assert(
    std::is_same_v<decltype(&libusb_control_transfer), decltype(ua::LibusbApi::control_transfer)>,
    "libusb_control_transfer must match the LibusbAbi.hpp function-pointer type");

int libusb_bulk_transfer(ua::LibusbDeviceHandle *handle, std::uint8_t endpoint, std::uint8_t *data,
                         int length, int *transferred, unsigned timeout_ms) {
    (void)handle;
    log_bulk(endpoint, timeout_ms);
    std::lock_guard lock(g_mutex);
    if (endpoint == 0x01) {
        *transferred = length;
        return ua::kLibusbSuccess;
    }
    if (endpoint == 0x81) {
        if (scenario() == Scenario::bulk_io_error) {
            *transferred = 0;
            return ua::kLibusbErrorIo;
        }
        if (scenario() == Scenario::stall) {
            *transferred = 0;
            return ua::kLibusbErrorTimeout;
        }
        if (scenario() == Scenario::partial_timeout) {
            const auto count = std::min({sizeof(kReplyFrame) - g_bulk_read_offset,
                                         static_cast<std::size_t>(length), std::size_t{2}});
            std::memcpy(data, kReplyFrame + g_bulk_read_offset, count);
            g_bulk_read_offset += count;
            *transferred = static_cast<int>(count);
            return ua::kLibusbErrorTimeout;
        }
        const int count = static_cast<int>(sizeof(kReplyFrame)) < length
                              ? static_cast<int>(sizeof(kReplyFrame))
                              : length;
        std::memcpy(data, kReplyFrame, static_cast<std::size_t>(count));
        *transferred = count;
        return ua::kLibusbSuccess;
    }
    *transferred = 0;
    return ua::kLibusbErrorNotFound;
}

int libusb_reset_device(ua::LibusbDeviceHandle *handle) {
    (void)handle;
    log_line("libusb_reset_device");
    std::lock_guard lock(g_mutex);
    if (scenario() == Scenario::reset_fails) {
        constexpr int kLibusbErrorOther = -99;
        return kLibusbErrorOther;
    }
    if (scenario() == Scenario::persistent_accessory ||
        scenario() == Scenario::persistent_accessory_new_address) {
        g_enumerations_until_present = 1;
        become_scenario("persistent-accessory-new-address");
        return ua::kLibusbSuccess;
    }
    if (scenario() == Scenario::debounced_accessory) {
        const int left = std::atoi(scenario_text() + kDebounced.size());
        if (left > 0) {
            become_scenario((std::string{kDebounced} + std::to_string(left - 1)).c_str());
            return ua::kLibusbSuccess;
        }
        g_mode = Mode::phone;
        g_enumerations_until_present = 1;
        become_scenario("happy");
        return ua::kLibusbErrorNotFound;
    }
    if (scenario() == Scenario::vanishes_on_reset) {
        become_scenario("absent");
        return ua::kLibusbErrorNotFound;
    }
    // A software reset re-enumerates the device in its default (phone) mode.
    g_mode = Mode::phone;
    if (scenario() == Scenario::stuck_accessory) {
        g_enumerations_until_present = 1;
        become_scenario("happy");
    }
    if (scenario() == Scenario::reset_transient_open_error) {
        g_enumerations_until_present = 1;
        g_open_failures_remaining = 1;
        become_scenario("happy");
        return ua::kLibusbErrorNotFound;
    }
    if (scenario() == Scenario::unknown_accessory) {
        g_enumerations_until_present = 1;
        return ua::kLibusbErrorNoDevice;
    }
    return ua::kLibusbSuccess;
}

} // extern "C"
