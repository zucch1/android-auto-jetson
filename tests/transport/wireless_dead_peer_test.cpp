// SPDX-License-Identifier: GPL-3.0-or-later
// A phone that vanishes from Wi-Fi without closing its TCP connection (#500).
#include "vanishing_phone.hpp"
#include "../../src/transport/TcpIo.hpp"
#include <aa/transport/Framing.hpp>
#include <aa/transport/TcpTransport.hpp>
#include <gtest/gtest.h>
#include <array>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace tr = aa::transport;

class WirelessDeadPeer : public ::testing::Test {
protected:
    std::unique_ptr<tr::TcpTransport> receiver;
    std::optional<transport_test::VanishingPhone> phone;
    aa::core::CancellationSource cancel;

    void SetUp() override {
        if (!transport_test::can_vanish()) GTEST_SKIP() << "needs a TCP socket filter, or user and network namespaces";
        auto listener = tr::TcpListener::listen("127.0.0.1", 0);
        ASSERT_TRUE(listener);
        phone.emplace(listener.value()->port());
        auto accepted = listener.value()->accept({Clock::now() + 1s, {}});
        ASSERT_TRUE(accepted);
        receiver = std::move(accepted).value();
        ASSERT_TRUE(receiver->open(cancel.get_token()));
    }
    static std::vector<std::byte> frame(std::size_t payload = 8) {
        auto frames = tr::encode_message({0, tr::MessageKind::specific, std::vector<std::byte>(payload)},
                                         tr::Encryption::plain, nullptr);
        EXPECT_TRUE(frames);
        return frames.value().front();
    }
    void expect_silent_end(Clock::time_point vanished, const aa::Error& error) {
        EXPECT_EQ(error.code(), aa::ErrorCode::transport_peer_silent) << aa::to_string(error.code());
        const auto elapsed = Clock::now() - vanished;
        // The phone's last segment may precede the drop by one probe interval.
        EXPECT_GE(elapsed, tr::kPeerSilenceLimit - 1200ms);
        // Room for a loaded machine, yet below the 7.5 s of a limit that restarts at a late send.
        EXPECT_LE(elapsed, tr::kPeerSilenceLimit + 2s);
    }
    // The link carried nothing for the stall, then the phone is heard again.
    void expect_survives_stall(bool data_in_flight) {
        const auto vanished = Clock::now();
        Clock::time_point heard_again;
        phone->vanish();
        if (data_in_flight) {
            for (int i = 0; i < 3; ++i) { ASSERT_TRUE(receiver->send(frame())); }
        }
        std::jthread back([&] {
            std::this_thread::sleep_for(3s);
            phone->reappear();
            heard_again = Clock::now();
            std::this_thread::sleep_for(4s);  // Past the limit, counted from the stall.
            phone->send(frame());
        });
        receiver->set_io_deadline(Clock::now() + 12s);
        const auto received = receiver->receive();
        if (!received) {
            back.join();
            if (heard_again - vanished > 3200ms) GTEST_SKIP() << "the machine was too busy to end the stall after 3 s";
        }
        ASSERT_TRUE(received) << aa::to_string(received.error().code());
        if (data_in_flight) { EXPECT_EQ(phone->available(), 3 * frame().size()); }
    }
};

TEST_F(WirelessDeadPeer, VanishedWhileIdle) {
    const auto vanished = Clock::now();
    phone->vanish();
    receiver->set_io_deadline(vanished + 12s);
    const auto received = receiver->receive();
    ASSERT_FALSE(received);
    expect_silent_end(vanished, received.error());
}

TEST_F(WirelessDeadPeer, VanishedWithDataInFlight) {
    const auto vanished = Clock::now();
    phone->vanish();
    // Sent late into the silence: it must not restart the limit.
    std::this_thread::sleep_for(2500ms);
    ASSERT_TRUE(receiver->send(frame()));
    receiver->set_io_deadline(vanished + 12s);
    const auto received = receiver->receive();
    ASSERT_FALSE(received);
    expect_silent_end(vanished, received.error());
}

TEST_F(WirelessDeadPeer, VanishedWhileSendIsBlocked) {
    const auto vanished = Clock::now();
    phone->vanish();
    receiver->set_io_deadline(vanished + 12s);
    const auto large = frame(16'000);
    for (;;) {
        const auto sent = receiver->send(large);
        if (sent) continue;
        expect_silent_end(vanished, sent.error());
        break;
    }
}

TEST_F(WirelessDeadPeer, QuietButPresent) {
    // Neither side sends anything; only the phone's kernel answers.
    receiver->set_io_deadline(Clock::now() + tr::kPeerSilenceLimit + 3s);
    const auto received = receiver->receive();
    ASSERT_FALSE(received);
    EXPECT_EQ(received.error().code(), aa::ErrorCode::timeout) << aa::to_string(received.error().code());
}

TEST_F(WirelessDeadPeer, StallWhileIdle) { expect_survives_stall(false); }
TEST_F(WirelessDeadPeer, StallWithDataInFlight) { expect_survives_stall(true); }
}
