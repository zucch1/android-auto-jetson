// SPDX-License-Identifier: GPL-3.0-or-later
// libusb-backed AOA link factory (task 28). Device evidence comes from the
// libusb ABI only (port path via libusb_get_port_numbers, which matches the
// kernel's sysfs port name); no sysfs or external header is involved. See
// LibusbWorld.hpp and the error mapping in aa/transport/UsbAoa.hpp.

#include "LibusbWorld.hpp"

#include "LibusbAbi.hpp"
#include "UsbAoaSwitch.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace aa::transport {
namespace usb_adapter {
namespace {

inline constexpr std::uint16_t kGoogleVendorId = 0x18D1;
inline constexpr std::uint16_t kAccessoryProductId = 0x2D00;
inline constexpr std::uint16_t kAccessoryAdbProductId = 0x2D01;
inline constexpr int kStringFetchLength = 255;
inline constexpr auto kReenumPollInterval = std::chrono::milliseconds(100);

[[nodiscard]] bool is_aoa_device(const UsbDeviceSnapshot &snapshot) {
    return snapshot.vendor_id == kGoogleVendorId && snapshot.product_id >= 0x2D00 &&
           snapshot.product_id <= 0x2D05;
}

// Keep supported accessory IDs in sync with 70-android-auto-receiver.rules.
[[nodiscard]] bool is_supported_accessory(const UsbDeviceSnapshot &snapshot) {
    return snapshot.vendor_id == kGoogleVendorId &&
           (snapshot.product_id == kAccessoryProductId ||
            snapshot.product_id == kAccessoryAdbProductId);
}

void wait_for_reenumeration(const core::Deadline &budget) {
    std::mutex mutex;
    std::condition_variable_any cv;
    std::unique_lock lock(mutex);
    cv.wait_until(lock, budget.cancellation,
                  std::min(budget.until, core::Deadline::Clock::now() + kReenumPollInterval),
                  [] { return false; });
}

// RAII libusb context shared by one factory instance.
class LibusbSession final {
  public:
    LibusbSession() = default;
    LibusbSession(const LibusbSession &) = delete;
    LibusbSession &operator=(const LibusbSession &) = delete;

    [[nodiscard]] core::Result<void> start() {
        auto loaded = LibusbApi::load();
        if (!loaded) {
            return loaded.error();
        }
        api_ = std::move(loaded.value());
        const int rc = api_.init(&ctx_);
        if (rc != kLibusbSuccess) {
            return map_libusb_error(rc);
        }
        return {};
    }

    ~LibusbSession() {
        if (api_.valid() && ctx_ != nullptr) {
            api_.exit(ctx_);
        }
    }

    [[nodiscard]] const LibusbApi &api() const noexcept { return api_; }
    [[nodiscard]] LibusbContext *context() const noexcept { return ctx_; }

  private:
    LibusbApi api_{};
    LibusbContext *ctx_{nullptr};
};

struct Candidate final {
    UsbDeviceSnapshot snapshot{};
    std::string port_path{};
    LibusbDevice *device{nullptr};
};

[[nodiscard]] std::string port_path_of(const LibusbApi &api, LibusbDevice *device) {
    std::uint8_t ports[7] = {};
    const int count = api.get_port_numbers(device, ports, 7);
    if (count <= 0) {
        return {};
    }
    std::string path = std::to_string(static_cast<int>(api.get_bus_number(device)));
    path.push_back('-');
    for (int i = 0; i < count; ++i) {
        if (i > 0) {
            path.push_back('.');
        }
        path += std::to_string(static_cast<int>(ports[i]));
    }
    return path;
}

// Enumerate and keep the descriptors + port paths; the device pointers are
// valid until the caller frees the list.
class Enumeration final {
  public:
    [[nodiscard]] core::Result<void> run(const LibusbApi &api, LibusbContext *ctx) {
        api_ = &api;
        const std::ptrdiff_t count = api.get_device_list(ctx, &list_);
        if (count < 0) {
            list_ = nullptr;
            return map_libusb_error(static_cast<int>(count));
        }
        candidates_.reserve(static_cast<std::size_t>(count));
        for (std::ptrdiff_t i = 0; i < count; ++i) {
            LibusbDeviceDescriptor descriptor{};
            if (api.get_device_descriptor(list_[i], &descriptor) != kLibusbSuccess) {
                continue;
            }
            Candidate candidate;
            candidate.device = list_[i];
            candidate.snapshot.bus = static_cast<int>(api.get_bus_number(list_[i]));
            candidate.snapshot.address = static_cast<int>(api.get_device_address(list_[i]));
            candidate.snapshot.vendor_id = descriptor.idVendor;
            candidate.snapshot.product_id = descriptor.idProduct;
            candidate.port_path = port_path_of(api, list_[i]);
            candidates_.push_back(std::move(candidate));
        }
        return {};
    }

    ~Enumeration() {
        if (api_ != nullptr && list_ != nullptr) {
            api_->free_device_list(list_, 1);
        }
    }

    Enumeration() = default;
    Enumeration(const Enumeration &) = delete;
    Enumeration &operator=(const Enumeration &) = delete;

    [[nodiscard]] const std::vector<Candidate> &candidates() const noexcept { return candidates_; }

  private:
    const LibusbApi *api_{nullptr};
    LibusbDevice **list_{nullptr};
    std::vector<Candidate> candidates_{};
};

[[nodiscard]] bool matches(const UsbDeviceSelector &selector, const Candidate &candidate) {
    if (candidate.port_path != selector.port_context) {
        return false;
    }
    if (selector.bus >= 0 && candidate.snapshot.bus != selector.bus) {
        return false;
    }
    if (selector.address >= 0 && candidate.snapshot.address != selector.address) {
        return false;
    }
    if (selector.vendor_id != 0 && candidate.snapshot.vendor_id != selector.vendor_id) {
        return false;
    }
    if (selector.product_id != 0 && candidate.snapshot.product_id != selector.product_id) {
        return false;
    }
    return true;
}

[[nodiscard]] core::Result<void> reset_device(const LibusbApi &api, LibusbDevice *device,
                                              AoaRecovery *recovery = nullptr) {
    const auto report = [&](std::string_view status) {
        if (recovery && recovery->reset_status) {
            recovery->reset_status(status);
        }
    };
    LibusbDeviceHandle *raw = nullptr;
    const int opened = api.open(device, &raw);
    if (opened != kLibusbSuccess) {
        const auto error = map_libusb_error(opened);
        report(to_string(error.code()));
        return error;
    }
    LibusbHandle handle(&api, raw);
    if (recovery && recovery->may_reset && !recovery->may_reset()) {
        return Error{ErrorCode::cancelled};
    }
    report("issued");
    // libusb's kernel port reset is synchronous and cannot be cancelled.
    const int reset = api.reset_device(handle.get());
    if (reset != kLibusbSuccess) {
        const auto error = map_libusb_error(reset);
        report(to_string(error.code()));
        return error;
    }
    report("ok");
    return {};
}

[[nodiscard]] std::string fetch_string(const LibusbApi &api, LibusbDeviceHandle *handle,
                                       std::uint8_t index, const core::Deadline &budget) {
    if (index == 0 || !budget.check()) {
        return {};
    }
    std::uint8_t buffer[kStringFetchLength] = {};
    // The libusb ASCII convenience API has an internal timeout that the caller
    // cannot shorten. Fetch the USB UTF-16 descriptor with bounded control I/O.
    const int languages = api.control_transfer(handle, 0x80, 6, 0x0300, 0, buffer,
                                                kStringFetchLength, budget.slice_ms(200));
    if (languages < 4 || !budget.check()) {
        return {};
    }
    const auto language = static_cast<std::uint16_t>(buffer[2] | (buffer[3] << 8U));
    const int length = api.control_transfer(
        handle, 0x80, 6, static_cast<std::uint16_t>(0x0300U | index), language, buffer,
        kStringFetchLength, budget.slice_ms(200));
    if (length < 2 || !budget.check()) {
        return {};
    }
    std::string text;
    const int end = std::min(length, static_cast<int>(buffer[0]));
    for (int offset = 2; offset + 1 < end; offset += 2) {
        text.push_back(buffer[offset + 1] == 0 && buffer[offset] < 128
                           ? static_cast<char>(buffer[offset]) : '?');
    }
    return text;
}

// Pre-switch endpoint-0 control transfers must not claim or detach interface 0.
[[nodiscard]] core::Result<LibusbHandle> open_with_strings(const LibusbApi &api, LibusbDevice *device,
                                                        UsbDeviceSnapshot &snapshot,
                                                        const core::Deadline &budget) {
    if (auto checked = budget.check(); !checked) {
        return checked.error();
    }
    LibusbDeviceHandle *raw = nullptr;
    const int rc = api.open(device, &raw);
    if (rc != kLibusbSuccess) {
        return map_libusb_error(rc);
    }
    LibusbHandle handle(&api, raw);
    LibusbDeviceDescriptor descriptor{};
    if (api.get_device_descriptor(device, &descriptor) == kLibusbSuccess) {
        snapshot.manufacturer = fetch_string(api, handle.get(), descriptor.iManufacturer, budget);
        snapshot.product = fetch_string(api, handle.get(), descriptor.iProduct, budget);
        snapshot.serial = fetch_string(api, handle.get(), descriptor.iSerialNumber, budget);
    }
    if (auto checked = budget.check(); !checked) {
        return checked.error();
    }
    return handle;
}

// Claim accessory interface 0 on the post-switch (re-enumerated) device,
// detaching a kernel driver first when one is bound. This is the ONLY place an
// interface claim happens: bulk transfers need it, AOA control transfers do not.
[[nodiscard]] core::Result<void> claim_accessory_interface(const LibusbApi &api,
                                                           LibusbHandle &handle) {
    const int active = api.kernel_driver_active(handle.get(), kAccessoryInterface);
    if (active > 0) {
        const int detached = api.detach_kernel_driver(handle.get(), kAccessoryInterface);
        if (detached != kLibusbSuccess && detached != kLibusbErrorNotSupported) {
            return map_libusb_error(detached);
        }
    }
    const int claimed = api.claim_interface(handle.get(), kAccessoryInterface);
    if (claimed != kLibusbSuccess) {
        return map_libusb_error(claimed);
    }
    return {};
}

class LibusbControlChannel final : public AoaControlChannel {
  public:
    LibusbControlChannel(const LibusbApi &api, LibusbHandle handle, core::Deadline budget) noexcept
        : api_(api), handle_(std::move(handle)), budget_(std::move(budget)) {}

    core::Result<std::vector<std::byte>> control_in(std::uint8_t request, std::uint16_t value,
                                                    std::uint16_t index,
                                                    std::uint16_t length) override {
        if (auto checked = budget_.check(); !checked) {
            return checked.error();
        }
        std::vector<std::byte> buffer(length);
        const int transferred = api_.control_transfer(
            handle_.get(), kAoaRequestIn, request, value, index,
            reinterpret_cast<std::uint8_t *>(buffer.data()), length,
            budget_.slice_ms(kAoaControlTimeoutMs));
        if (transferred < 0) {
            return map_libusb_error(transferred);
        }
        buffer.resize(static_cast<std::size_t>(transferred));
        return buffer;
    }

    core::Result<std::size_t> control_out(std::uint8_t request, std::uint16_t value,
                                          std::uint16_t index,
                                          std::span<const std::byte> payload) override {
        if (auto checked = budget_.check(); !checked) {
            return checked.error();
        }
        const auto *data = reinterpret_cast<const std::uint8_t *>(payload.data());
        const int transferred = api_.control_transfer(
            handle_.get(), kAoaRequestOut, request, value, index, const_cast<std::uint8_t *>(data),
            static_cast<std::uint16_t>(payload.size()), budget_.slice_ms(kAoaControlTimeoutMs));
        if (transferred < 0) {
            return map_libusb_error(transferred);
        }
        return static_cast<std::size_t>(transferred);
    }

  private:
    const LibusbApi &api_;
    LibusbHandle handle_;
    core::Deadline budget_;
};

class LibusbBulkPipe final : public UsbBulkPipe {
  public:
    LibusbBulkPipe(const LibusbApi &api, LibusbHandle handle) noexcept
        : api_(api), handle_(std::move(handle)) {}

    core::Result<std::size_t> read(std::span<std::byte> buffer, unsigned timeout_ms) override {
        return transfer(kAccessoryBulkIn, buffer, timeout_ms);
    }

    core::Result<std::size_t> write(std::span<const std::byte> data, unsigned timeout_ms) override {
        return transfer(kAccessoryBulkOut,
                        std::span<std::byte>{const_cast<std::byte *>(data.data()), data.size()},
                        timeout_ms);
    }

    void close() noexcept override { handle_.close(); }

  private:
    core::Result<std::size_t> transfer(std::uint8_t endpoint, std::span<std::byte> buffer,
                                       unsigned timeout_ms) {
        if (!handle_) {
            return Error{ErrorCode::transport_closed};
        }
        if (buffer.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return Error{ErrorCode::invalid_argument};
        }
        int transferred = 0;
        const int rc = api_.bulk_transfer(
            handle_.get(), endpoint, reinterpret_cast<std::uint8_t *>(buffer.data()),
            static_cast<int>(buffer.size()), &transferred, timeout_ms);
        if (rc == kLibusbSuccess) {
            return static_cast<std::size_t>(transferred);
        }
        if (rc == kLibusbErrorTimeout) {
            // A bounded wait with no (or partial) data is not an endpoint
            // failure: report what moved and let the caller re-poll/cancel.
            return static_cast<std::size_t>(std::max(transferred, 0));
        }
        return map_libusb_error(rc);
    }

    const LibusbApi &api_;
    LibusbHandle handle_;
};

class LibusbLinkFactory final : public AoaLinkFactory {
  public:
    explicit LibusbLinkFactory(LibusbClock clock = {}) : clock_(std::move(clock)) {}

    core::Result<void> start() {
        auto started = session_.start();
        live_ = started.has_value();
        return started;
    }

    core::Result<void> switch_to_accessory(const UsbDeviceSelector &selector,
                                           const AoaAccessoryInfo &info,
                                           UsbDeviceSnapshot &pre_switch,
                                           AoaSwitchReport &switch_report) override {
        if (!live_) {
            return Error{ErrorCode::transport_unavailable};
        }
        auto validated = validate_selector(selector);
        if (!validated) {
            return validated.error();
        }
        AoaRecovery local_recovery;
        auto &recovery = recovery_ ? *recovery_ : local_recovery;
        // Once a device already in accessory mode has been reset, bound the
        // wait for phone-mode re-enumeration even when the caller
        // passed an unbounded startup deadline so a phone that stays in
        // accessory mode times out cleanly instead of hanging forever.
        auto reenum_until = core::Deadline::Clock::time_point::max();
        if (recovery.resets > 0) {
            reenum_until = now() + std::chrono::milliseconds{kResetReenumWaitMs.count};
        }
        const auto check_budget = [&]() -> core::Result<void> {
            if (deadline_.cancellation.stop_requested()) {
                return Error{ErrorCode::cancelled};
            }
            if (deadline_.until != core::Deadline::Clock::time_point::max() &&
                core::Deadline::Clock::now() >= deadline_.until) {
                return Error{ErrorCode::timeout};
            }
            if (reenum_until != core::Deadline::Clock::time_point::max() &&
                now() >= reenum_until) {
                return Error{ErrorCode::timeout};
            }
            return {};
        };
        const auto io_budget = [&]() -> core::Deadline {
            auto until = deadline_.until;
            if (reenum_until != core::Deadline::Clock::time_point::max()) {
                const auto remaining = reenum_until - now();
                const auto mapped = core::Deadline::Clock::now() +
                                    std::max(core::Deadline::Clock::duration::zero(), remaining);
                until = std::min(until, mapped);
            }
            return core::Deadline{until, deadline_.cancellation};
        };
        const auto wait_step = [&]() {
            if (clock_.wait_until) {
                auto target = now() + kReenumPollInterval;
                if (reenum_until != core::Deadline::Clock::time_point::max()) {
                    target = std::min(target, reenum_until);
                }
                clock_.wait_until(target, deadline_.cancellation);
                return;
            }
            wait_for_reenumeration(io_budget());
        };
        for (;;) {
            if (auto checked = check_budget(); !checked) {
                return checked.error();
            }
            const auto budget = io_budget();
            Enumeration enumeration;
            auto enumerated = enumeration.run(session_.api(), session_.context());
            if (!enumerated) {
                return enumerated.error();
            }
            const auto &candidates = enumeration.candidates();
            const auto found =
                std::find_if(candidates.begin(), candidates.end(),
                             [&](const auto &candidate) { return matches(selector, candidate); });
            if (found != candidates.end() && !is_aoa_device(found->snapshot)) {
                pre_switch = found->snapshot;
                auto handle =
                    open_with_strings(session_.api(), found->device, pre_switch, budget);
                if (!handle) {
                    const auto code = handle.error().code();
                    if (recovery.resets > 0 &&
                        (code == ErrorCode::transport_closed ||
                         code == ErrorCode::transport_unavailable ||
                         code == ErrorCode::transport_io ||
                         code == ErrorCode::timeout)) {
                        // Right after a USB reset the re-enumerating device can
                        // briefly be unavailable or waiting on udev permissions.
                        wait_step();
                        continue;
                    }
                    return handle.error();
                }
                if (recovery.resets > 0 && pre_switch.serial.empty()) {
                    wait_step();
                    continue;
                }
                LibusbControlChannel channel(session_.api(), std::move(handle.value()), budget);
                auto switched = run_aoa_switch(channel, info, switch_report);
                if (!switched) {
                    const auto code = switched.error().code();
                    const bool permanent =
                        switch_report.failed_at == "get-protocol-version" ||
                        switch_report.failed_at == "get-protocol-length" ||
                        code == ErrorCode::invalid_argument ||
                        code == ErrorCode::transport_malformed_frame ||
                        code == ErrorCode::cancelled;
                    if (recovery.resets > 0 && !permanent) {
                        wait_step();
                        continue;
                    }
                    return switched.error();
                }
                return {};
            }
            if (found != candidates.end() && !is_supported_accessory(found->snapshot)) {
                return Error{ErrorCode::transport_unavailable};
            }
            if (recovery.resets == 0 && found == candidates.end()) {
                return Error{ErrorCode::transport_unavailable};
            }
            const bool reset_due =
                recovery.resets == 0 ||
                (recovery.resets < kMaxResets &&
                 now() - recovery.last_reset >= std::chrono::milliseconds{kResetRetryMs.count});
            if (found != candidates.end() && reset_due) {
                // The existing AOA configuration lacks the original phone-mode
                // VID/PID. Reset the exact enumerated device, then require
                // fresh phone-mode descriptors before any switch or admission.
                if (auto checked = check_budget(); !checked) {
                    return checked.error();
                }
                ++recovery.resets;
                const auto reset = reset_device(session_.api(), found->device, &recovery);
                recovery.last_reset = now();
                if (!reset && reset.error().code() != ErrorCode::transport_closed &&
                    reset.error().code() != ErrorCode::transport_unavailable) {
                    return reset.error();
                }
                // Start the bounded re-enumeration window after the synchronous
                // kernel reset returns so reset latency does not consume it.
                reenum_until =
                    recovery.last_reset + std::chrono::milliseconds{kResetReenumWaitMs.count};
                // A disconnect during the reset can invalidate the handle.
                // Re-enumerate to determine whether the device changed modes.
                continue;
            }
            wait_step();
        }
    }

    core::Result<std::unique_ptr<UsbBulkPipe>>
    claim_accessory(const UsbDeviceSelector &selector, UsbDeviceSnapshot &post_switch) override {
        if (!live_) {
            return Error{ErrorCode::transport_unavailable};
        }
        auto validated = validate_selector(selector);
        if (!validated) {
            return validated.error();
        }
        const core::Deadline budget{
            std::min(deadline_.until, core::Deadline::Clock::now() +
                                          std::chrono::milliseconds{kAccessoryWaitMs.count}),
            deadline_.cancellation};
        for (;;) {
            if (auto checked = budget.check(); !checked) {
                return checked.error();
            }
            Enumeration enumeration;
            auto enumerated = enumeration.run(session_.api(), session_.context());
            if (!enumerated) {
                return enumerated.error();
            }
            const Candidate *found = nullptr;
            for (const auto &candidate : enumeration.candidates()) {
                if (is_supported_accessory(candidate.snapshot) &&
                    candidate.port_path == selector.port_context) {
                    found = &candidate;
                    break;
                }
            }
            if (found != nullptr) {
                post_switch = found->snapshot;
                LibusbDevice *device = found->device;
                auto handle = open_with_strings(session_.api(), device, post_switch, budget);
                if (!handle) {
                    const auto code = handle.error().code();
                    if (code == ErrorCode::transport_closed ||
                        code == ErrorCode::transport_unavailable) {
                        wait_for_reenumeration(budget);
                        continue;
                    }
                    return handle.error();
                }
                auto claimed = claim_accessory_interface(session_.api(), handle.value());
                if (!claimed) {
                    const auto code = claimed.error().code();
                    if (code == ErrorCode::transport_closed ||
                        code == ErrorCode::transport_unavailable) {
                        wait_for_reenumeration(budget);
                        continue;
                    }
                    return claimed.error();
                }
                return std::unique_ptr<UsbBulkPipe>(
                    std::make_unique<LibusbBulkPipe>(session_.api(), std::move(handle.value())));
            }
            wait_for_reenumeration(budget);
        }
    }

  private:
    [[nodiscard]] core::Deadline::Clock::time_point now() const {
        return clock_.now ? clock_.now() : core::Deadline::Clock::now();
    }

    LibusbClock clock_{};
    LibusbSession session_{};
    bool live_{false};
};

} // namespace

core::Result<std::unique_ptr<AoaLinkFactory>> make_libusb_link_factory() {
    return make_libusb_link_factory_with_clock({});
}

core::Result<std::unique_ptr<AoaLinkFactory>>
make_libusb_link_factory_with_clock(LibusbClock clock) {
    auto factory = std::make_unique<LibusbLinkFactory>(std::move(clock));
    auto started = factory->start();
    if (!started) {
        return started.error();
    }
    return std::unique_ptr<AoaLinkFactory>(std::move(factory));
}

core::Result<void>
leave_accessory_mode_with_clock(const UsbDeviceSelector &selector, const core::Deadline &deadline,
                                const std::function<bool()> &may_reset,
                                const LibusbClock &clock) {
    using Time = core::Deadline::Clock::time_point;
    if (auto validated = validate_selector(selector); !validated) {
        return validated.error();
    }
    LibusbSession session;
    if (auto started = session.start(); !started) {
        return started.error();
    }
    const auto now = [&] { return clock.now ? clock.now() : core::Deadline::Clock::now(); };
    AoaRecovery recovery;
    recovery.may_reset = may_reset;
    std::optional<Time> absent_since;
    for (;;) {
        if (auto checked = deadline.check(); !checked) {
            return checked.error();
        }
        Enumeration enumeration;
        if (auto enumerated = enumeration.run(session.api(), session.context()); !enumerated) {
            return enumerated.error();
        }
        const auto &candidates = enumeration.candidates();
        const auto found =
            std::find_if(candidates.begin(), candidates.end(),
                         [&](const auto &candidate) { return matches(selector, candidate); });
        if (found == candidates.end()) {
            if (!absent_since) {
                absent_since = now();
            } else if (now() - *absent_since >= std::chrono::milliseconds{kLeftAccessoryMs.count}) {
                return {};
            }
        } else if (!is_aoa_device(found->snapshot)) {
            return {};
        } else if (!is_supported_accessory(found->snapshot)) {
            return Error{ErrorCode::transport_unavailable};
        } else {
            absent_since.reset();
            const auto since = now() - recovery.last_reset;
            if (recovery.resets == 0 ||
                (recovery.resets < kMaxResets &&
                 since >= std::chrono::milliseconds{kResetRetryMs.count})) {
                ++recovery.resets;
                const auto reset = reset_device(session.api(), found->device, &recovery);
                recovery.last_reset = now();
                // Gone during the reset is what leaving looks like.
                if (!reset && reset.error().code() != ErrorCode::transport_closed &&
                    reset.error().code() != ErrorCode::transport_unavailable) {
                    return reset.error();
                }
                continue;
            }
            if (since >= std::chrono::milliseconds{kResetReenumWaitMs.count}) {
                return Error{ErrorCode::timeout};
            }
        }
        if (clock.wait_until) {
            clock.wait_until(now() + kReenumPollInterval, deadline.cancellation);
        } else {
            wait_for_reenumeration(deadline);
        }
    }
}

core::Result<void> validate_selector(const UsbDeviceSelector &selector) {
    const std::string &port = selector.port_context;
    if (port.empty() || port.size() > 64) {
        return Error{ErrorCode::invalid_argument};
    }
    std::size_t i = 0;
    auto digits = [&port, &i] {
        std::size_t count = 0;
        while (i < port.size() && port[i] >= '0' && port[i] <= '9') {
            ++i;
            ++count;
        }
        return count;
    };
    if (digits() == 0) {
        return Error{ErrorCode::invalid_argument};
    }
    if (i >= port.size() || port[i] != '-') {
        return Error{ErrorCode::invalid_argument};
    }
    ++i;
    if (digits() == 0) {
        return Error{ErrorCode::invalid_argument};
    }
    while (i < port.size()) {
        if (port[i] != '.') {
            return Error{ErrorCode::invalid_argument};
        }
        ++i;
        if (digits() == 0) {
            return Error{ErrorCode::invalid_argument};
        }
    }
    return {};
}

} // namespace usb_adapter

core::Result<UsbDeviceSnapshot> observe_usb_device(const UsbDeviceSelector &selector) {
    using namespace usb_adapter;
    auto validated = validate_selector(selector);
    if (!validated) {
        return validated.error();
    }
    LibusbSession session;
    auto started = session.start();
    if (!started) {
        return started.error();
    }
    Enumeration enumeration;
    auto enumerated = enumeration.run(session.api(), session.context());
    if (!enumerated) {
        return enumerated.error();
    }
    for (const auto &candidate : enumeration.candidates()) {
        if (matches(selector, candidate)) {
            return candidate.snapshot;
        }
    }
    return Error{ErrorCode::transport_unavailable};
}

core::Result<void> reset_port_device(const UsbDeviceSelector &selector) {
    using namespace usb_adapter;
    auto validated = validate_selector(selector);
    if (!validated) {
        return validated.error();
    }
    LibusbSession session;
    auto started = session.start();
    if (!started) {
        return started.error();
    }
    Enumeration enumeration;
    auto enumerated = enumeration.run(session.api(), session.context());
    if (!enumerated) {
        return enumerated.error();
    }
    const Candidate *found = nullptr;
    for (const auto &candidate : enumeration.candidates()) {
        if (matches(selector, candidate)) {
            found = &candidate;
            break;
        }
    }
    if (found == nullptr) {
        return Error{ErrorCode::transport_unavailable};
    }
    return reset_device(session.api(), found->device);
}

core::Result<void> leave_accessory_mode(const UsbDeviceSelector &selector,
                                        const core::Deadline &deadline,
                                        const std::function<bool()> &may_reset) {
    return usb_adapter::leave_accessory_mode_with_clock(selector, deadline, may_reset, {});
}

} // namespace aa::transport
