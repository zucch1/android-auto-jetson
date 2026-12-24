// SPDX-License-Identifier: GPL-3.0-or-later
// AOA bulk endpoint and connection pipeline (task 28). See UsbAoaEndpoint.hpp
// and the error mapping in aa/transport/UsbAoa.hpp.

#include "UsbAoaEndpoint.hpp"

#include "LibusbWorld.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace aa::transport {
namespace usb_adapter {

UsbAoaEndpoint::UsbAoaEndpoint(std::unique_ptr<AoaLinkFactory> factory, UsbDeviceSelector selector,
                               AoaAccessoryInfo info, WiredAdmission admit) noexcept
    : factory_(std::move(factory)), selector_(std::move(selector)), info_(std::move(info)),
      admit_(std::move(admit)) {}

UsbAoaEndpoint::~UsbAoaEndpoint() { close(); }

core::Result<std::unique_ptr<UsbAoaEndpoint>>
UsbAoaEndpoint::make(std::unique_ptr<AoaLinkFactory> factory, UsbDeviceSelector selector,
                     AoaAccessoryInfo info, WiredAdmission admit) {
    if (!factory) {
        return Error{ErrorCode::invalid_argument};
    }
    return std::unique_ptr<UsbAoaEndpoint>(new UsbAoaEndpoint(
        std::move(factory), std::move(selector), std::move(info), std::move(admit)));
}

core::Result<void> UsbAoaEndpoint::open() {
    return open(core::Deadline{std::min(io_deadline_, core::Deadline::Clock::now() +
                                                       std::chrono::milliseconds{kAccessoryWaitMs.count}), {}});
}

core::Result<void> UsbAoaEndpoint::open(const core::Deadline &deadline, AoaRecovery *recovery) {
    if (opened_) {
        return {};
    }
    if (terminal_) {
        return Error{ErrorCode::transport_closed};
    }
    if (auto checked = deadline.check(); !checked) {
        terminal_ = true;
        return checked.error();
    }
    factory_->set_connect_deadline(deadline);
    auto validated = validate_selector(selector_);
    if (!validated) {
        terminal_ = true;
        return validated.error();
    }
    AoaRecovery local_recovery;
    auto &attempt = recovery ? *recovery : local_recovery;
    auto &claim = attempt.pending_claim_;
    if (claim && core::Deadline::Clock::now() >= claim->until) {
        claim.reset();
    }
    if (!claim) {
        factory_->set_recovery(&attempt);
        auto switched = factory_->switch_to_accessory(selector_, info_, pre_switch_, switch_report_);
        factory_->set_recovery(nullptr);
        if (!switched) {
            terminal_ = true;
            const auto checked = deadline.check();
            return checked ? switched.error() : checked.error();
        }
        // Keep the phone-mode evidence if this slice expires after START.
        claim.emplace(AoaRecovery::PendingClaim{
            std::move(pre_switch_), std::move(switch_report_),
            core::Deadline::Clock::now() + std::chrono::milliseconds{kAccessoryWaitMs.count}});
    }
    const core::Deadline claim_deadline{std::min(deadline.until, claim->until),
                                        deadline.cancellation};
    factory_->set_connect_deadline(claim_deadline);
    auto pipe = factory_->claim_accessory(selector_, post_switch_);
    if (auto checked = claim_deadline.check(); !checked) {
        if (pipe) {
            pipe.value()->close();
        }
        terminal_ = true;
        return checked.error();
    }
    if (!pipe) {
        claim.reset();
        terminal_ = true;
        return pipe.error();
    }
    pre_switch_ = std::move(claim->phone);
    switch_report_ = std::move(claim->report);
    claim.reset();
    // AOA enumeration success is never trust: the identity captured from BOTH
    // descriptor observations must pass admission before the pipe is usable.
    identity_ = build_wired_identity(pre_switch_, post_switch_, selector_.port_context);
    auto admitted = admit_wired_identity(identity_, admit_);
    if (!admitted) {
        pipe.value()->close();
        terminal_ = true;
        return admitted.error();
    }
    pipe_ = std::move(pipe.value());
    opened_ = true;
    return {};
}

unsigned UsbAoaEndpoint::silence_slice_ms(unsigned timeout_ms) const noexcept {
    if (!silence_limit_) {
        return timeout_ms;
    }
    // Never zero: libusb reads that as an infinite timeout.
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(*silence_limit_ - silence_).count();
    return static_cast<unsigned>(std::clamp<std::int64_t>(left, 1, timeout_ms));
}

core::Result<std::size_t> UsbAoaEndpoint::listen(std::span<std::byte> buffer, unsigned timeout_ms) {
    const unsigned slice = silence_slice_ms(timeout_ms);
    const auto started = core::Deadline::Clock::now();
    auto count = pipe_->read(buffer, slice);
    if (!count) {
        return count;
    }
    if (count.value() > 0) {
        silence_ = {};
        return count;
    }
    // Capped, so a thread that was stopped during the transfer counts one slice at most.
    silence_ += std::min<core::Deadline::Clock::duration>(core::Deadline::Clock::now() - started,
                                                          std::chrono::milliseconds{slice});
    if (silence_limit_ && silence_ >= *silence_limit_) {
        return Error{ErrorCode::transport_peer_silent};
    }
    return count;
}

core::Result<void> UsbAoaEndpoint::listen_while_blocked(std::chrono::milliseconds blocked) {
    if (!silence_limit_) {
        return {};
    }
    std::array<std::byte, 4096> buffer{};
    const auto count = listen(buffer, 5); // waiting bytes arrive at once; this only allows for load
    if (!count) {
        return count.error();
    }
    if (count.value() > 0) {
        early_bytes_.insert(early_bytes_.end(), buffer.begin(),
                            buffer.begin() + static_cast<std::ptrdiff_t>(count.value()));
        return {};
    }
    silence_ += blocked;
    if (silence_ >= *silence_limit_) {
        return Error{ErrorCode::transport_peer_silent};
    }
    return {};
}

std::size_t UsbAoaEndpoint::take_early_bytes(std::span<std::byte> buffer) {
    const auto count = std::min(buffer.size(), early_bytes_.size());
    const auto end = early_bytes_.begin() + static_cast<std::ptrdiff_t>(count);
    std::copy(early_bytes_.begin(), end, buffer.begin());
    early_bytes_.erase(early_bytes_.begin(), end);
    return count;
}

core::Result<std::size_t> UsbAoaEndpoint::read(std::span<std::byte> buffer,
                                               const core::CancellationToken &token) {
    if (!opened_ || terminal_ || !pipe_) {
        return Error{ErrorCode::transport_closed};
    }
    if (buffer.empty()) {
        return std::size_t{0};
    }
    // Gate P2-4 read audit: unlike write, a zero-progress IN timeout is the
    // NORMAL quiet-channel case (waiting for the phone), so it must NOT count
    // toward a stall bound - a bound here would fail healthy idle channels and
    // race the cancellation contract. This wait is interruptible and its bound
    // is the cancellation token (ByteEndpoint.hpp), one kBulkTransferTimeoutMs
    // slice at a time; write carries the zero-progress stall bound instead.
    for (;;) {
        const core::Deadline budget{io_deadline_, token};
        if (checkpoint_) {
            checkpoint_();
        }
        if (auto checked = budget.check(); !checked) {
            close();
            return checked.error();
        }
        if (token.stop_requested()) {
            close();
            return Error{ErrorCode::cancelled};
        }
        if (const auto early = take_early_bytes(buffer); early > 0) {
            return early;
        }
        auto count = listen(buffer, budget.slice_ms(kBulkTransferTimeoutMs));
        if (checkpoint_) {
            checkpoint_();
        }
        if (auto checked = budget.check(); !checked) {
            close();
            return checked.error();
        }
        if (!count) {
            close();
            return count.error();
        }
        if (count.value() > 0) {
            return count.value();
        }
    }
}

core::Result<std::optional<std::size_t>>
UsbAoaEndpoint::poll_read(std::span<std::byte> buffer, const core::CancellationToken &token,
                          core::Deadline::Clock::time_point until) {
    if (!opened_ || terminal_ || !pipe_) {
        return Error{ErrorCode::transport_closed};
    }
    if (checkpoint_) {
        checkpoint_();
    }
    const core::Deadline lifetime{io_deadline_, token};
    if (auto checked = lifetime.check(); !checked) {
        close();
        return checked.error();
    }
    if (buffer.empty()) {
        return std::optional<std::size_t>{0};
    }
    if (const auto early = take_early_bytes(buffer); early > 0) {
        return std::optional<std::size_t>{early};
    }
    // libusb uses integer milliseconds; zero means INFINITE, so yield when
    // less than one millisecond remains rather than exceeding the poll budget.
    const auto now = core::Deadline::Clock::now();
    const auto transfer_until = std::min(until, io_deadline_);
    const auto left = now >= transfer_until ? 0 :
        std::chrono::duration_cast<std::chrono::milliseconds>(transfer_until - now).count();
    if (left < 1) {
        if (auto checked = lifetime.check(); !checked) {
            close();
            return checked.error();
        }
        return std::optional<std::size_t>{};
    }
    const auto timeout = static_cast<unsigned>(
        std::min<std::int64_t>(left, kBulkTransferTimeoutMs));
    auto count = listen(buffer, timeout);
    if (checkpoint_) {
        checkpoint_();
    }
    if (auto checked = lifetime.check(); !checked) {
        close();
        return checked.error();
    }
    if (!count) {
        close();
        return count.error();
    }
    // UsbBulkPipe zero is a transfer timeout, not ByteEndpoint EOF. Partial
    // timeout progress must still reach the parser even if this slice expired.
    if (count.value() == 0) {
        return std::optional<std::size_t>{};
    }
    return std::optional<std::size_t>{count.value()};
}

core::Result<std::size_t> UsbAoaEndpoint::write(std::span<const std::byte> data,
                                                const core::CancellationToken &token) {
    if (!opened_ || terminal_ || !pipe_) {
        return Error{ErrorCode::transport_closed};
    }
    if (data.empty()) {
        return std::size_t{0};
    }
    // Without a caller deadline retain the legacy finite stall bound. With a
    // deadline, zero progress is retryable; positive progress returns its exact
    // count so FrameStreamIO advances the offset without replaying any bytes.
    constexpr int kMaxZeroProgressWrites = 3;
    int zero_progress = 0;
    const core::Deadline budget{
        std::min(io_deadline_, core::Deadline::Clock::now() + std::chrono::seconds{5}), token};
    for (;;) {
        if (checkpoint_) {
            checkpoint_();
        }
        if (auto checked = budget.check(); !checked) {
            close();
            return checked.error();
        }
        if (token.stop_requested()) {
            close();
            return Error{ErrorCode::cancelled};
        }
        const unsigned slice = silence_slice_ms(budget.slice_ms(kBulkTransferTimeoutMs));
        const auto started = core::Deadline::Clock::now();
        auto count = pipe_->write(data, slice);
        const auto blocked = std::min(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          core::Deadline::Clock::now() - started),
                                      std::chrono::milliseconds{slice});
        if (checkpoint_) {
            checkpoint_();
        }
        if (auto checked = budget.check(); !checked) {
            close();
            return checked.error();
        }
        if (!count) {
            close();
            return count.error();
        }
        if (count.value() > 0) {
            return count.value();
        }
        // A dead app stops reading too, so this write may never move again.
        if (auto alive = listen_while_blocked(blocked); !alive) {
            close();
            return alive.error();
        }
        if (++zero_progress >= kMaxZeroProgressWrites &&
            io_deadline_ == core::Deadline::Clock::time_point::max()) {
            close();
            return Error{ErrorCode::transport_io};
        }
    }
}

void UsbAoaEndpoint::close() noexcept {
    terminal_ = true;
    opened_ = false;
    if (pipe_) {
        pipe_->close();
    }
}

trust::WiredIdentity build_wired_identity(const UsbDeviceSnapshot &pre_switch,
                                          const UsbDeviceSnapshot &post_switch,
                                          const std::string &port_context) {
    trust::WiredIdentity identity;
    auto hex4 = [](std::uint16_t value) {
        char buffer[5] = {};
        const char *digits = "0123456789abcdef";
        buffer[0] = digits[(value >> 12U) & 0xFU];
        buffer[1] = digits[(value >> 8U) & 0xFU];
        buffer[2] = digits[(value >> 4U) & 0xFU];
        buffer[3] = digits[value & 0xFU];
        return std::string{buffer};
    };
    identity.usb_vendor_id = hex4(pre_switch.vendor_id);
    identity.usb_product_id = hex4(pre_switch.product_id);
    identity.usb_serial = pre_switch.serial;
    identity.aoa_manufacturer = post_switch.manufacturer;
    identity.aoa_model = post_switch.product;
    identity.aoa_serial = post_switch.serial;
    identity.port_context = port_context;
    return identity;
}

core::Result<void> admit_wired_identity(const trust::WiredIdentity &identity,
                                        const WiredAdmission &admit) {
    // Fail closed on unusable identity material before any trust question.
    const auto key = trust::validated_wired_phone_key(identity);
    if (!key) {
        return key.error();
    }
    if (!admit) {
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    if (!admit(identity)) {
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    return {};
}

core::Result<UsbAoaLink> connect_aoa(std::unique_ptr<AoaLinkFactory> factory,
                                      const UsbDeviceSelector &selector,
                                      const AoaAccessoryInfo &info, const WiredAdmission &admit,
                                      const core::Deadline &deadline,
                                      trust::WiredIdentity *attempted_identity,
                                      AoaRecovery *recovery) {
    // The admission callback is the one seam that sees the CAPTURED identity of
    // a refused attempt: record it there so callers can attribute the rejection
    // (additive out-param; the admission decision itself is unchanged).
    WiredAdmission observed = admit;
    if (attempted_identity != nullptr) {
        observed = [&admit, attempted_identity](const trust::WiredIdentity &identity) {
            const bool admitted = admit ? admit(identity) : false;
            if (!admitted) {
                *attempted_identity = identity;
            }
            return admitted;
        };
    }
    auto endpoint = UsbAoaEndpoint::make(std::move(factory), selector, info, std::move(observed));
    if (!endpoint) {
        return endpoint.error();
    }
    auto opened = endpoint.value()->open(deadline, recovery);
    if (!opened) {
        return opened.error();
    }
    UsbAoaLink link;
    link.identity = endpoint.value()->identity();
    link.pre_switch = endpoint.value()->pre_switch();
    link.post_switch = endpoint.value()->post_switch();
    link.switch_report = endpoint.value()->switch_report();
    link.endpoint = std::move(endpoint.value());
    return link;
}

} // namespace usb_adapter

WiredAdmission admit_via(const trust::TrustStore &store) {
    return [&store](const trust::WiredIdentity &identity) {
        const auto key = trust::validated_wired_phone_key(identity);
        if (!key) {
            return false;
        }
        return trust::allows_session(store.lookup(trust::PhoneIdentity{key.value()}));
    };
}

core::Result<UsbAoaLink> connect_usb_aoa(const UsbDeviceSelector &selector,
                                          const AoaAccessoryInfo &info,
                                          const WiredAdmission &admit,
                                          const core::Deadline &deadline,
                                          trust::WiredIdentity *attempted_identity,
                                          AoaRecovery *recovery) {
    if (auto checked = deadline.check(); !checked) {
        return checked.error();
    }
    auto world = usb_adapter::make_libusb_link_factory();
    if (!world) {
        return world.error();
    }
    return usb_adapter::connect_aoa(std::move(world.value()), selector, info, admit, deadline,
                                    attempted_identity, recovery);
}

core::Result<std::unique_ptr<ByteEndpoint>>
create_usb_aoa_endpoint(const UsbDeviceSelector &selector, const AoaAccessoryInfo &info,
                        const WiredAdmission &admit) {
    auto world = usb_adapter::make_libusb_link_factory();
    if (!world) {
        return world.error();
    }
    auto endpoint =
        usb_adapter::UsbAoaEndpoint::make(std::move(world.value()), selector, info, admit);
    if (!endpoint) {
        return endpoint.error();
    }
    return std::unique_ptr<ByteEndpoint>(std::move(endpoint.value()));
}

} // namespace aa::transport
