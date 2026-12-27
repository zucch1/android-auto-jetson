// SPDX-License-Identifier: GPL-3.0-or-later
// LibusbWorld contract tests (task-28 pre-merge fix round): the real adapter
// code driven against the fake libusb runtime (fake_libusb.cpp, loaded through
// the production dlopen path). F1: the pre-switch path must run the AOA switch
// over endpoint-0 control transfers WITHOUT detaching or claiming interface 0
// (a claim there can disrupt an existing binding or fail an otherwise valid
// switch), and the accessory-mode claim is what fails/succeeds independently.
// F5: reset_port_device() must honor the FULL selector, never resetting a
// replacement device that does not match it.

#include "../src/transport/usb_adapter/LibusbWorld.hpp"

#include "../src/transport/usb_adapter/UsbAoaEndpoint.hpp"

#include <aa/core/Error.hpp>
#include <aa/transport/UsbAoa.hpp>
#include <aa/transport/UsbByteTransport.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <unistd.h>

#include <gtest/gtest.h>

namespace {

namespace tr = aa::transport;
namespace ua = aa::transport::usb_adapter;
using aa::ErrorCode;

const std::string &log_path() {
    static const std::string path = [] {
        const auto file = std::filesystem::temp_directory_path() /
                          ("aa_fake_libusb_" + std::to_string(::getpid()) + ".log");
        return file.string();
    }();
    return path;
}

void set_scenario(const char *scenario) {
    ::setenv("AA_FAKE_LIBUSB_SCENARIO", scenario, 1);
    ::setenv("AA_FAKE_LIBUSB_LOG", log_path().c_str(), 1);
    std::remove(log_path().c_str());
}

std::string read_log() {
    std::ifstream in{log_path()};
    std::ostringstream body;
    body << in.rdbuf();
    return body.str();
}

bool contains(const std::string &text, const std::string &needle) {
    return text.find(needle) != std::string::npos;
}

int count_of(const std::string &text, const std::string &needle) {
    int count = 0;
    std::size_t at = 0;
    while ((at = text.find(needle, at)) != std::string::npos) {
        ++count;
        at += needle.size();
    }
    return count;
}

tr::UsbDeviceSelector phone_selector() {
    return tr::UsbDeviceSelector{"1-2.1", -1, -1, 0x04E8, 0x6860};
}

tr::WiredAdmission admit_all() {
    return [](const aa::trust::WiredIdentity &) { return true; };
}

TEST(UsbAoaWorld, PreSwitchClaimRefusalStillCompletesSwitch) {
    set_scenario("claim-fail-always");
    auto factory = ua::make_libusb_link_factory();
    ASSERT_TRUE(factory.has_value()) << "fake libusb harness must be on LD_LIBRARY_PATH";

    aa::transport::UsbDeviceSnapshot pre{};
    aa::transport::AoaSwitchReport report{};
    auto switched =
        factory.value()->switch_to_accessory(phone_selector(), tr::AoaAccessoryInfo{}, pre, report);

    ASSERT_TRUE(switched.has_value()) << "switch must not need an interface claim";
    EXPECT_TRUE(report.started);
    EXPECT_EQ(report.steps.size(), 6u);
    std::string log = read_log();
    EXPECT_TRUE(contains(log, "libusb_init"));
    EXPECT_TRUE(contains(log, "libusb_control_transfer:51:0"));
    EXPECT_TRUE(contains(log, "libusb_control_transfer:53:0"));
    EXPECT_EQ(count_of(log, "libusb_control_transfer:52:"), 6);
    EXPECT_FALSE(contains(log, "libusb_claim_interface"))
        << "pre-switch path must not claim interface 0";
    EXPECT_FALSE(contains(log, "libusb_detach_kernel_driver"))
        << "pre-switch path must not detach a kernel driver";

    aa::transport::UsbDeviceSnapshot post{};
    auto claimed = factory.value()->claim_accessory(phone_selector(), post);
    ASSERT_FALSE(claimed.has_value());
    EXPECT_EQ(claimed.error().code(), ErrorCode::transport_io);
    log = read_log();
    EXPECT_EQ(count_of(log, "libusb_claim_interface"), 1)
        << "the post-switch claim is what fails, independently of the switch";
}

TEST(UsbAoaWorld, PreSwitchClaimRefusalDoesNotBlockPipeline) {
    set_scenario("claim-fail-pre");
    auto factory = ua::make_libusb_link_factory();
    ASSERT_TRUE(factory.has_value()) << "fake libusb harness must be on LD_LIBRARY_PATH";

    auto link = ua::connect_aoa(std::move(factory.value()), phone_selector(),
                                tr::AoaAccessoryInfo{}, admit_all());

    ASSERT_TRUE(link.has_value())
        << "phone-mode claim refusal must not fail the switch or the accessory claim";
    EXPECT_TRUE(link.value().switch_report.started);
    std::string log = read_log();
    const std::size_t start = log.find("libusb_control_transfer:53:0");
    const std::size_t claim = log.find("libusb_claim_interface");
    ASSERT_NE(start, std::string::npos);
    ASSERT_NE(claim, std::string::npos);
    EXPECT_LT(start, claim) << "the claim must happen AFTER the AOA switch";
    EXPECT_EQ(count_of(log, "libusb_claim_interface"), 1);
}

TEST(UsbAoaWorld, ResetSkipsReplacementDeviceOutsideSelector) {
    set_scenario("replacement");

    auto reset = tr::reset_port_device(phone_selector());

    ASSERT_FALSE(reset.has_value());
    EXPECT_EQ(reset.error().code(), ErrorCode::transport_unavailable);
    std::string log = read_log();
    EXPECT_TRUE(contains(log, "libusb_init"));
    EXPECT_FALSE(contains(log, "libusb_reset_device"))
        << "a replacement device that does not match the selector must not be reset";

    tr::UsbDeviceSelector wrong_bus{"1-2.1", 2, -1, 0x04E8, 0x6860};
    auto reset_bus = tr::reset_port_device(wrong_bus);
    ASSERT_FALSE(reset_bus.has_value());
    EXPECT_FALSE(contains(read_log(), "libusb_reset_device"));
}

TEST(UsbAoaWorld, ResetMatchesFullSelectorAndResetsTarget) {
    set_scenario("happy");

    auto reset = tr::reset_port_device(phone_selector());

    ASSERT_TRUE(reset.has_value());
    EXPECT_TRUE(contains(read_log(), "libusb_reset_device"))
        << "a device that matches the full selector must be reset (test not vacuous)";
}

TEST(UsbAoaWorld, BoundedDescriptorReadsPreserveAdmissionIdentity) {
    set_scenario("claim-fail-pre");
    auto factory = ua::make_libusb_link_factory();
    ASSERT_TRUE(factory.has_value());
    const aa::trust::WiredIdentity expected{"04e8", "6860", "TEST-SERIAL-001",
                                          "Android", "Android Auto", "HU-AAAAAA001", "1-2.1"};

    auto link = ua::connect_aoa(
        std::move(factory.value()), phone_selector(), tr::AoaAccessoryInfo{},
        [&](const aa::trust::WiredIdentity &identity) { return identity == expected; });

    ASSERT_TRUE(link.has_value());
    EXPECT_EQ(link.value().identity, expected);
    EXPECT_EQ(link.value().pre_switch.manufacturer, "SAMSUNG");
    EXPECT_EQ(link.value().pre_switch.product, "SAMSUNG_Android");
    EXPECT_TRUE(contains(read_log(), "libusb_control_transfer:6:1033"));
    EXPECT_EQ(count_of(read_log(), "libusb_claim_interface"), 1);
    EXPECT_FALSE(contains(read_log(), "libusb_detach_kernel_driver"));
}

TEST(UsbAoaWorld, AlreadyInAccessoryModeResetsAndAdmitsTheFreshPhoneIdentity) {
    set_scenario("stuck-accessory");
    const aa::trust::WiredIdentity approved{
        "04e8", "6860", "TEST-SERIAL-001", "Android", "Android Auto", "HU-AAAAAA001", "1-2.1"};
    auto link = tr::connect_usb_aoa(tr::UsbDeviceSelector{"1-2.1"}, {},
                                    [&](const auto &identity) { return identity == approved; });

    ASSERT_TRUE(link.has_value());
    EXPECT_EQ(link.value().identity, approved);
    EXPECT_EQ(link.value().pre_switch.vendor_id, 0x04E8);
    EXPECT_TRUE(link.value().switch_report.started);
    const auto log = read_log();
    EXPECT_EQ(count_of(log, "libusb_reset_device"), 1);
    EXPECT_LT(log.find("libusb_reset_device"), log.find("libusb_control_transfer:53:0"));
}

TEST(UsbAoaWorld, ResetReturningNotFoundWaitsForReenumerationAndRetriesTransientOpenError) {
    set_scenario("reset-transient-open-error");
    const aa::trust::WiredIdentity approved{
        "04e8", "6860", "TEST-SERIAL-001", "Android", "Android Auto", "HU-AAAAAA001", "1-2.1"};
    std::vector<std::string> statuses;
    tr::AoaRecovery recovery;
    recovery.reset_status = [&](std::string_view status) { statuses.emplace_back(status); };

    auto link = tr::connect_usb_aoa(
        tr::UsbDeviceSelector{"1-2.1"}, {},
        [&](const auto &identity) { return identity == approved; }, {}, nullptr, &recovery);

    ASSERT_TRUE(link.has_value());
    EXPECT_EQ(link.value().identity, approved);
    EXPECT_EQ(link.value().pre_switch.vendor_id, 0x04E8);
    EXPECT_TRUE(link.value().switch_report.started);
    EXPECT_EQ(statuses, (std::vector<std::string>{"issued", "transport_unavailable"}));
    const auto log = read_log();
    EXPECT_EQ(count_of(log, "libusb_reset_device"), 1);
    EXPECT_GE(count_of(log, "libusb_open"), 3);
    EXPECT_LT(log.find("libusb_reset_device"), log.find("libusb_control_transfer:53:0"));
}

TEST(UsbAoaWorld, UnapprovedAccessoryWithTheSameAoaStringsIsRefusedAfterReset) {
    set_scenario("unknown-accessory");
    const aa::trust::WiredIdentity approved{
        "04e8", "6860", "TEST-SERIAL-001", "Android", "Android Auto", "HU-AAAAAA001", "1-2.1"};
    auto unknown = approved;
    unknown.usb_serial = "TEST-SERIAL-OTHER";
    aa::trust::WiredIdentity refused;
    auto link = tr::connect_usb_aoa(
        tr::UsbDeviceSelector{"1-2.1"}, {},
        [&](const auto &identity) { return identity == approved; }, {}, &refused);

    ASSERT_FALSE(link.has_value());
    EXPECT_EQ(link.error().code(), ErrorCode::transport_unauthorized_peer);
    EXPECT_EQ(refused, unknown);
    EXPECT_EQ(count_of(read_log(), "libusb_reset_device"), 1);
    EXPECT_FALSE(contains(read_log(), "libusb_bulk_transfer"));
}

TEST(UsbAoaWorld, PersistentAccessoryModeNeverReachesAdmission) {
    set_scenario("persistent-accessory");
    const aa::core::Deadline budget{
        aa::core::Deadline::Clock::now() + std::chrono::milliseconds{250}, {}};
    auto link = tr::connect_usb_aoa(
        tr::UsbDeviceSelector{"1-2.1"}, {},
        [](const auto &) {
            ADD_FAILURE() << "accessory descriptors reached admission";
            return true;
        },
        budget);

    ASSERT_FALSE(link.has_value());
    EXPECT_EQ(link.error().code(), ErrorCode::timeout);
    const auto log = read_log();
    EXPECT_EQ(count_of(log, "libusb_reset_device"), 1);
    EXPECT_FALSE(contains(log, "libusb_control_transfer:53:0"));
    EXPECT_FALSE(contains(log, "libusb_claim_interface"));
}

// Drives connect_aoa() on a fake clock and records when each reset is issued.
struct ResetRun final {
    using TimePoint = aa::core::Deadline::Clock::time_point;

    ResetRun() {
        recovery.reset_status = [this](std::string_view status) {
            if (status == "issued") {
                resets.push_back(elapsed());
            } else {
                results.emplace_back(status);
            }
        };
    }

    // One open attempt with no deadline, cancelled once `stop_at` has passed.
    aa::core::Result<tr::UsbAoaLink>
    open(std::chrono::milliseconds stop_at = std::chrono::hours{1}) {
        aa::core::CancellationSource stop;
        auto factory = ua::make_libusb_link_factory_with_clock(
            {[this] { return now; },
             [&](TimePoint until, const aa::core::CancellationToken &) {
                 now = until;
                 if (elapsed() >= stop_at) {
                     stop.request_stop();
                 }
             }});
        if (!factory) {
            return factory.error();
        }
        return ua::connect_aoa(
            std::move(factory.value()), tr::UsbDeviceSelector{"1-2.1"}, {},
            [this](const auto &identity) {
                ++admissions;
                return identity == approved;
            },
            {TimePoint::max(), stop.get_token()}, nullptr, &recovery);
    }

    [[nodiscard]] std::chrono::milliseconds elapsed() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - start);
    }

    const aa::trust::WiredIdentity approved{
        "04e8", "6860", "TEST-SERIAL-001", "Android", "Android Auto", "HU-AAAAAA001", "1-2.1"};
    const TimePoint start{std::chrono::seconds{100}};
    TimePoint now{start};
    tr::AoaRecovery recovery;
    std::vector<std::chrono::milliseconds> resets;
    std::vector<std::string> results;
    int admissions{0};
};

using Times = std::vector<std::chrono::milliseconds>;
using namespace std::chrono_literals;

TEST(UsbAoaWorld, ResetsAgainUntilThePhoneLeavesAccessoryMode) {
    set_scenario("debounced-accessory-4");
    ResetRun run;
    const auto link = run.open();

    ASSERT_TRUE(link.has_value());
    EXPECT_EQ(link.value().identity, run.approved);
    EXPECT_EQ(run.resets, (Times{0ms, 3s, 6s, 9s, 12s}));
    EXPECT_EQ(run.results, (std::vector<std::string>{"ok", "ok", "ok", "ok", "transport_unavailable"}));
    EXPECT_LT(run.elapsed(), 13s);
    EXPECT_EQ(count_of(read_log(), "libusb_control_transfer:53:0"), 1);
}

TEST(UsbAoaWorld, ResetCountAndIntervalSurviveReconnectSlices) {
    set_scenario("debounced-accessory-2");
    ResetRun run;
    auto link = run.open(1s);
    for (auto slice = 2s; !link && slice <= 10s; slice += 1s) {
        EXPECT_EQ(link.error().code(), ErrorCode::cancelled);
        link = run.open(slice);
    }

    ASSERT_TRUE(link.has_value());
    EXPECT_EQ(link.value().identity, run.approved);
    EXPECT_EQ(run.resets, (Times{0ms, 3s, 6s}));
}

TEST(UsbAoaWorld, PhoneThatNeverLeavesAccessoryModeTimesOutAfterTheLastReset) {
    set_scenario("persistent-accessory");
    ResetRun run;
    const auto link = run.open();

    ASSERT_FALSE(link.has_value());
    EXPECT_EQ(link.error().code(), ErrorCode::timeout);
    EXPECT_EQ(run.resets, (Times{0ms, 3s, 6s, 9s, 12s}));
    EXPECT_EQ(run.elapsed(), 17s);
    EXPECT_EQ(run.admissions, 0);
    // Later slices of the same recovery keep waiting without more resets.
    EXPECT_FALSE(run.open().has_value());
    const auto log = read_log();
    EXPECT_EQ(count_of(log, "libusb_reset_device"), 5);
    EXPECT_FALSE(contains(log, "libusb_control_transfer:53:0"));
    EXPECT_FALSE(contains(log, "libusb_claim_interface"));
}

TEST(UsbAoaWorld, CancellationBetweenResetsStopsAtOnce) {
    set_scenario("persistent-accessory");
    ResetRun run;
    const auto link = run.open(4s);

    ASSERT_FALSE(link.has_value());
    EXPECT_EQ(link.error().code(), ErrorCode::cancelled);
    EXPECT_EQ(run.elapsed(), 4s);
    EXPECT_EQ(run.resets, (Times{0ms, 3s}));
}

TEST(UsbAoaWorld, PhoneUnpluggedAfterAResetTimesOutWithoutMoreResets) {
    set_scenario("vanishes-on-reset");
    ResetRun run;
    const auto link = run.open();

    ASSERT_FALSE(link.has_value());
    EXPECT_EQ(link.error().code(), ErrorCode::timeout);
    EXPECT_EQ(run.elapsed(), 5s);
    EXPECT_EQ(run.resets, (Times{0ms}));
}

// #539: a phone left in accessory mode keeps a car session open.
struct LeaveRun final {
    using TimePoint = aa::core::Deadline::Clock::time_point;

    aa::core::Result<void> leave(std::chrono::milliseconds stop_at = std::chrono::hours{1}) {
        aa::core::CancellationSource stop;
        return ua::leave_accessory_mode_with_clock(
            tr::UsbDeviceSelector{"1-2.1"}, {TimePoint::max(), stop.get_token()},
            [this] {
                if (elapsed() < told_to_stop) resets.push_back(elapsed());
                return elapsed() < told_to_stop;
            },
            {[this] { return now; },
             [&](TimePoint until, const aa::core::CancellationToken &) {
                 now = until;
                 if (elapsed() >= stop_at) stop.request_stop();
             }});
    }
    [[nodiscard]] std::chrono::milliseconds elapsed() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - start);
    }

    const TimePoint start{std::chrono::seconds{100}};
    TimePoint now{start};
    std::chrono::milliseconds told_to_stop{std::chrono::hours{1}};
    Times resets;
};

TEST(UsbAoaWorld, LeavingAccessoryModeResetsUntilThePhoneIsBackAndNeverSwitches) {
    set_scenario("debounced-accessory-4");
    LeaveRun run;
    EXPECT_TRUE(run.leave());
    EXPECT_EQ(run.resets, (Times{0ms, 3s, 6s, 9s, 12s}));
    EXPECT_LT(run.elapsed(), 13s);
    const auto log = read_log();
    EXPECT_FALSE(contains(log, "libusb_control_transfer"));
    EXPECT_FALSE(contains(log, "libusb_claim_interface"));
}

TEST(UsbAoaWorld, LeavingAccessoryModeLeavesOtherDevicesAloneAndIsBounded) {
    for (const auto *scenario : {"happy", "absent", "unsupported-accessory"}) {
        SCOPED_TRACE(scenario);
        set_scenario(scenario);
        LeaveRun run;
        EXPECT_EQ(run.leave().has_value(), std::string{scenario} != "unsupported-accessory");
        EXPECT_TRUE(run.resets.empty());
        EXPECT_LE(run.elapsed(), 2s);
    }
    set_scenario("vanishes-on-reset");
    LeaveRun gone;
    EXPECT_TRUE(gone.leave());
    EXPECT_EQ(gone.resets, (Times{0ms}));
    EXPECT_EQ(gone.elapsed(), 2s);

    set_scenario("persistent-accessory");
    LeaveRun stuck;
    const auto left = stuck.leave();
    ASSERT_FALSE(left);
    EXPECT_EQ(left.error().code(), ErrorCode::timeout);
    EXPECT_EQ(stuck.resets, (Times{0ms, 3s, 6s, 9s, 12s}));
    EXPECT_EQ(stuck.elapsed(), 17s);

    set_scenario("persistent-accessory");
    LeaveRun cancelled;
    const auto stopped = cancelled.leave(4s);
    ASSERT_FALSE(stopped);
    EXPECT_EQ(stopped.error().code(), ErrorCode::cancelled);
    EXPECT_EQ(cancelled.elapsed(), 4s);

    // Told to stop with the token not fired yet: no further reset.
    set_scenario("persistent-accessory");
    LeaveRun told;
    told.told_to_stop = 4s;
    const auto refused = told.leave();
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), ErrorCode::cancelled);
    EXPECT_EQ(told.resets, (Times{0ms, 3s}));
    EXPECT_EQ(count_of(read_log(), "libusb_reset_device"), 2);
}

TEST(UsbAoaWorld, FailedStartupResetReturnsTypedError) {
    set_scenario("reset-fails");
    const auto link = tr::connect_usb_aoa(tr::UsbDeviceSelector{"1-2.1"}, {}, admit_all());
    ASSERT_FALSE(link.has_value());
    EXPECT_EQ(link.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(count_of(read_log(), "libusb_reset_device"), 1);
}

TEST(UsbAoaWorld, UnsupportedAccessoryModeIsNeitherResetNorSwitched) {
    set_scenario("unsupported-accessory");
    const auto link = tr::connect_usb_aoa(tr::UsbDeviceSelector{"1-2.1"}, {}, admit_all());
    ASSERT_FALSE(link.has_value());
    EXPECT_EQ(link.error().code(), ErrorCode::transport_unavailable);
    const auto log = read_log();
    EXPECT_FALSE(contains(log, "libusb_reset_device"));
    EXPECT_FALSE(contains(log, "libusb_control_transfer"));
}

TEST(UsbAoaWorld, NextSliceClaimsAccessoryUsingTheCompletedSwitch) {
    set_scenario("delayed-accessory");
    const tr::UsbDeviceSelector selector{"1-2.1"};
    tr::AoaRecovery recovery;
    const aa::core::Deadline first{
        aa::core::Deadline::Clock::now() + std::chrono::milliseconds{200}, {}};
    const auto retry = tr::connect_usb_aoa(selector, {}, admit_all(), first, nullptr, &recovery);
    ASSERT_FALSE(retry.has_value());
    EXPECT_EQ(retry.error().code(), ErrorCode::timeout);

    const auto link = tr::connect_usb_aoa(selector, {}, admit_all(), {}, nullptr, &recovery);
    ASSERT_TRUE(link.has_value());
    EXPECT_EQ(link.value().identity.usb_vendor_id, "04e8");
    EXPECT_EQ(link.value().identity.usb_serial, "TEST-SERIAL-001");
    EXPECT_TRUE(link.value().switch_report.started);
    const auto log = read_log();
    EXPECT_EQ(count_of(log, "libusb_control_transfer:53:0"), 1);
    EXPECT_FALSE(contains(log, "libusb_reset_device"));
}

TEST(UsbAoaWorld, ExpiredCallerDeadlinePreventsAccessoryClaim) {
    set_scenario("happy");
    auto factory = ua::make_libusb_link_factory();
    ASSERT_TRUE(factory.has_value());
    factory.value()->set_connect_deadline({aa::core::Deadline::Clock::now(), {}});
    tr::UsbDeviceSnapshot post;

    auto claimed = factory.value()->claim_accessory(phone_selector(), post);

    ASSERT_FALSE(claimed.has_value());
    EXPECT_EQ(claimed.error().code(), ErrorCode::timeout);
    EXPECT_FALSE(contains(read_log(), "libusb_claim_interface"));
}

TEST(UsbAoaWorld, PollBoundsRealLibusbTimeoutAndIdleDoesNotCloseInput) {
    set_scenario("stall");
    auto factory = ua::make_libusb_link_factory();
    ASSERT_TRUE(factory.has_value());
    auto link = ua::connect_aoa(std::move(factory.value()), phone_selector(), {}, admit_all());
    ASSERT_TRUE(link.has_value());
    auto transport = tr::UsbByteTransport::over_endpoint(std::move(link.value().endpoint));
    ASSERT_TRUE(transport.has_value());
    std::remove(log_path().c_str());
    auto idle = transport.value()->poll_receive(aa::core::Deadline::Clock::now() +
                                                std::chrono::milliseconds{5});
    ASSERT_TRUE(idle.has_value());
    EXPECT_FALSE(idle.value().has_value());
    const auto log = read_log();
    EXPECT_EQ(count_of(log, "libusb_bulk_transfer:81:"), 1);
    EXPECT_FALSE(contains(log, "libusb_close"));
    const auto at = log.find("libusb_bulk_transfer:81:");
    ASSERT_NE(at, std::string::npos);
    const auto timeout = std::stoul(log.substr(at + std::string{"libusb_bulk_transfer:81:"}.size()));
    EXPECT_GE(timeout, 1u);
    EXPECT_LE(timeout, 5u);

    ::setenv("AA_FAKE_LIBUSB_SCENARIO", "happy", 1);
    auto got = transport.value()->poll_receive(aa::core::Deadline::Clock::now() +
                                               std::chrono::seconds{1});
    ASSERT_TRUE(got.has_value());
    ASSERT_TRUE(got.value().has_value());
    EXPECT_EQ(got.value()->size(), 10u);
    EXPECT_FALSE(contains(read_log(), "libusb_close"));
}

TEST(UsbAoaWorld, PollPreservesPartialLibusbTimeoutProgressAcrossIdleYields) {
    set_scenario("partial-timeout");
    auto factory = ua::make_libusb_link_factory();
    ASSERT_TRUE(factory.has_value());
    auto link = ua::connect_aoa(std::move(factory.value()), phone_selector(), {}, admit_all());
    ASSERT_TRUE(link.has_value());
    auto transport = tr::UsbByteTransport::over_endpoint(std::move(link.value().endpoint));
    ASSERT_TRUE(transport.has_value());
    for (int i = 0; i < 5; ++i) {
        auto got = transport.value()->poll_receive(aa::core::Deadline::Clock::now() +
                                                   std::chrono::seconds{1});
        ASSERT_TRUE(got.has_value());
        EXPECT_EQ(got.value().has_value(), i == 4);
        if (got.value()) {
            const std::vector<std::byte> expected{
                std::byte{0x00}, std::byte{0x03}, std::byte{0x00}, std::byte{0x06},
                std::byte{0x00}, std::byte{0x02}, std::byte{0x00}, std::byte{0x01},
                std::byte{0x00}, std::byte{0x06}};
            EXPECT_EQ(*got.value(), expected);
        }
        ::setenv("AA_FAKE_LIBUSB_SCENARIO", "stall", 1);
        auto idle = transport.value()->poll_receive(aa::core::Deadline::Clock::now() +
                                                    std::chrono::seconds{1});
        ASSERT_TRUE(idle.has_value());
        EXPECT_FALSE(idle.value().has_value());
        ::setenv("AA_FAKE_LIBUSB_SCENARIO", "partial-timeout", 1);
    }
}

TEST(UsbAoaWorld, PollRealIoErrorRemainsTypedAndTerminal) {
    set_scenario("bulk-io-error");
    auto factory = ua::make_libusb_link_factory();
    ASSERT_TRUE(factory.has_value());
    auto link = ua::connect_aoa(std::move(factory.value()), phone_selector(), {}, admit_all());
    ASSERT_TRUE(link.has_value());
    auto transport = tr::UsbByteTransport::over_endpoint(std::move(link.value().endpoint));
    ASSERT_TRUE(transport.has_value());
    std::remove(log_path().c_str());
    auto got = transport.value()->poll_receive(aa::core::Deadline::Clock::now() +
                                               std::chrono::seconds{1});
    ASSERT_FALSE(got.has_value());
    EXPECT_EQ(got.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(count_of(read_log(), "libusb_close"), 1);
    auto after = transport.value()->poll_receive(aa::core::Deadline::Clock::now());
    ASSERT_FALSE(after.has_value());
    EXPECT_EQ(after.error().code(), ErrorCode::transport_closed);
    EXPECT_EQ(count_of(read_log(), "libusb_bulk_transfer:81:"), 1);
    EXPECT_EQ(count_of(read_log(), "libusb_close"), 1);
}

} // namespace
