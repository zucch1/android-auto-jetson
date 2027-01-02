// SPDX-License-Identifier: GPL-3.0-or-later
// Linked into a copy of the managed bench worker in place of USB and TLS: a
// phone that plays the three tones of docs/scripted-phone.md and sends small
// pictures, one credit at a time. It takes the same commands, one per line, on the
// Unix socket $AA_SCRIPTED_PHONE. `pings` adds how long the worker took to answer
// its pings, and the pictures it acknowledged.
#include "ScriptedAudio.hpp"
#include "harness.hpp"

#include <aa/app/WiredLink.hpp>
#include <aa/transport/TlsTransport.hpp>
#include <aa/trust/Store.hpp>

#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;
namespace tr = aa::transport;
namespace p = aa::protocol;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<std::byte>;

struct Wire {
    std::mutex mutex;
    std::condition_variable_any changed;
    std::deque<Bytes> to_worker, to_phone;
    bool closed{};
};

// Waits and calls the checkpoint as UsbAoaEndpoint does: one transfer of at
// most 200 ms, which only data from the phone cuts short.
class Link final : public tr::Transport {
public:
    explicit Link(std::shared_ptr<Wire> wire) : wire_(std::move(wire)) {}
    ~Link() override { close(); }
    tr::Kind kind() const noexcept override { return tr::Kind::usb_aoa; }
    aa::core::Result<void> open(aa::core::CancellationToken token) override {
        token_ = token;
        return {};
    }
    void set_io_checkpoint(std::function<void()> checkpoint) override { checkpoint_ = std::move(checkpoint); }
    aa::core::Result<void> send(std::span<const std::byte> frame) override {
        check();
        const std::lock_guard lock(wire_->mutex);
        if (wire_->closed) return aa::Error{aa::ErrorCode::transport_closed};
        wire_->to_phone.emplace_back(frame.begin(), frame.end());
        wire_->changed.notify_all();
        return {};
    }
    aa::core::Result<Bytes> receive() override {
        for (;;) {
            auto got = poll_receive(Clock::now() + 200ms);
            if (!got) return got.error();
            if (got.value()) return std::move(*got.value());
        }
    }
    aa::core::Result<std::optional<Bytes>> poll_receive(Clock::time_point until) override {
        check();
        std::optional<Bytes> frame;
        {
            std::unique_lock lock(wire_->mutex);
            wire_->changed.wait_until(lock, token_, std::min(until, Clock::now() + 200ms),
                                      [&] { return wire_->closed || !wire_->to_worker.empty(); });
            if (token_.stop_requested()) return aa::Error{aa::ErrorCode::cancelled};
            if (!wire_->to_worker.empty()) {
                frame = std::move(wire_->to_worker.front());
                wire_->to_worker.pop_front();
            } else if (wire_->closed) {
                return aa::Error{aa::ErrorCode::transport_closed};
            }
        }
        check();
        return frame;
    }
    void close() noexcept override {
        const std::lock_guard lock(wire_->mutex);
        wire_->closed = true;
        wire_->changed.notify_all();
    }

private:
    void check() { if (checkpoint_) checkpoint_(); }
    std::shared_ptr<Wire> wire_;
    aa::core::CancellationToken token_;
    std::function<void()> checkpoint_;
};

class Phone {
public:
    explicit Phone(std::shared_ptr<Wire> wire) : wire_(std::move(wire)) {
        (void)cipher_.step_handshake();
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        if (const char* path = std::getenv("AA_SCRIPTED_PHONE"))
            std::strncpy(address.sun_path, path, sizeof address.sun_path - 1);
        socket_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (::connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) std::abort();
    }
    void run() {
        raw(wiredtest::control_frame(p::encode(p::VersionResponse{1, 6, 0}).value()));
        raw(wiredtest::control_frame(p::encode(p::EncapsulatedSsl{{std::byte{1}}}).value()));
        raw(wiredtest::discovery_request_frame());
        for (const int service : {99, 100, 101, 102, 105}) raw(wiredtest::open_request_frame(service));
        const auto receive = [this](std::uint8_t channel, Bytes payload) { send(channel, std::move(payload)); };
        // Its GNSS fixes, as Maps asks: location, as often as they come.
        send(105, {std::byte{0x80}, std::byte{1}, std::byte{8}, std::byte{1}, std::byte{16}, std::byte{0}});
        send(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value());
        send(99, p::encode(p::AvSinkStart{1, 0}).value());
        voices_.begin(receive);
        say(R"({"event":"ready"})");
        for (Clock::time_point ping{}, picture{}; hear();) {
            voices_.step(receive);
            if (shown_ == pictures_ && Clock::now() - picture >= 33ms) {
                picture = Clock::now();
                ++pictures_;
                Bytes message(11); // id 0, a stamp of 0, one byte
                send(99, std::move(message));
            }
            for (const auto& line : commands()) {
                if (line == "unplug") { // the cable, without a goodbye
                    const std::lock_guard lock(wire_->mutex);
                    wire_->closed = true;
                    wire_->changed.notify_all();
                } else if (line == "pings") {
                    say(R"({"event":"pings","answered":)" + std::to_string(answered_) + R"(,"worst_ms":)" +
                        std::to_string(std::exchange(worst_, {}).count()) + R"(,"pictures":)" +
                        std::to_string(shown_) + "}");
                } else if (line == "oversize") {
                    send(100, Bytes(10 + 4801 * 4));
                } else {
                    voices_.command(line, receive);
                }
            }
            if (Clock::now() - ping >= 100ms) {
                ping = Clock::now();
                send(0, p::encode(p::PingRequest{ping.time_since_epoch().count(), false, {}}).value());
            }
        }
    }

private:
    void say(const std::string& json) { (void)::send(socket_, (json + "\n").data(), json.size() + 1, MSG_NOSIGNAL); }
    void raw(Bytes frame) {
        const std::lock_guard lock(wire_->mutex);
        wire_->to_worker.push_back(std::move(frame));
        wire_->changed.notify_all();
    }
    void send(std::uint8_t channel, Bytes payload) {
        auto frames = tr::encode_message({channel, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, &cipher_);
        for (auto& frame : frames.value()) raw(std::move(frame));
    }
    // What the worker sent within the next 2 ms. False once the link is gone.
    bool hear() {
        std::unique_lock lock(wire_->mutex);
        (void)wire_->changed.wait_for(lock, 2ms, [&] { return wire_->closed || !wire_->to_phone.empty(); });
        if (wire_->closed) return false;
        for (const auto& bytes : std::exchange(wire_->to_phone, {})) {
            const auto frame = tr::decode_frame(bytes);
            if (!frame) continue;
            const bool sealed = frame.value().header.encryption == tr::Encryption::encrypted;
            const auto plain = sealed ? cipher_.open(frame.value().payload) : frame.value().payload;
            if (!plain || plain.value().size() < 2) continue;
            take(frame.value().header.channel, plain.value());
        }
        return true;
    }
    void take(std::uint8_t channel, const Bytes& message) {
        if (channel == 99 && message[0] == std::byte{0x80} && message[1] == std::byte{0x04}) ++shown_;
        if (channel >= 100 && channel <= 102 && message[0] == std::byte{0x80} && message[1] == std::byte{0x04}) {
            for (std::int32_t stream = 1; stream < 10'000; ++stream) {
                if (message != p::encode_av_sink_ack(stream).value()) continue;
                if (!voices_.credit(channel - 100U, stream, heard_)) say(R"({"event":"wrong_credit"})");
                break;
            }
        } else if (channel == 0 && message[1] == std::byte{19} && message.size() > 3) {
            voices_.focus(static_cast<std::uint32_t>(message[3]), message.size() > 5 && message[5] == std::byte{1});
        } else if (const auto pong = p::decode_ping_response(message); channel == 0 && pong) {
            ++answered_;
            heard_ = Clock::time_point{Clock::duration{pong.value().timestamp}};
            worst_ = std::max(worst_, std::chrono::duration_cast<std::chrono::milliseconds>(
                                          Clock::now().time_since_epoch() -
                                          Clock::duration{pong.value().timestamp}));
        }
    }
    std::vector<std::string> commands() {
        std::vector<std::string> lines;
        char chunk[256];
        const auto size = ::recv(socket_, chunk, sizeof chunk, MSG_DONTWAIT);
        if (size > 0) buffer_.append(chunk, static_cast<std::size_t>(size));
        for (std::size_t end; (end = buffer_.find('\n')) != std::string::npos; buffer_.erase(0, end + 1))
            lines.push_back(buffer_.substr(0, end));
        return lines;
    }

    std::shared_ptr<Wire> wire_;
    int socket_{-1};
    std::string buffer_;
    wiredtest::FakeHandshakeCipher cipher_{1};
    std::uint64_t answered_{}, pictures_{}, shown_{};
    Clock::time_point heard_{}; // when the newest answered ping was sent
    std::chrono::milliseconds worst_{};
    scripted::Voices voices_{{100, 101, 102}, [this](const std::string& json) { say(json); }};
};
} // namespace

aa::core::Result<aa::app::WiredLink>
scripted_open(const tr::UsbDeviceSelector&, const tr::AoaAccessoryInfo&, const aa::trust::TrustStore& store,
              const aa::core::Deadline&, aa::trust::WiredIdentity*, tr::AoaRecovery*)
    asm("__wrap__ZN2aa3app15open_wired_linkERKNS_9transport17UsbDeviceSelectorERKNS1_16AoaAccessoryInfoERKNS_5trust10TrustStoreERKNS_4core8DeadlineEPNS8_13WiredIdentityEPNS1_11AoaRecoveryE");
aa::core::Result<aa::app::WiredLink>
scripted_open(const tr::UsbDeviceSelector&, const tr::AoaAccessoryInfo&, const aa::trust::TrustStore& store,
              const aa::core::Deadline&, aa::trust::WiredIdentity*, tr::AoaRecovery*) {
    const auto& phones = static_cast<const aa::trust::ApprovedPhoneStore&>(store).phones();
    const auto& identity = std::get<aa::trust::WiredIdentity>(phones.front().identity);
    auto wire = std::make_shared<Wire>();
    std::thread([wire] { Phone{wire}.run(); }).detach(); // the phone outlives its link
    return aa::app::WiredLink{std::make_unique<Link>(wire), aa::app::wired_phone_identity(identity).value()};
}

std::unique_ptr<tr::HandshakingCipher> scripted_cipher(const std::function<bool()>&)
    asm("__wrap__ZN2aa9transport28make_client_handshake_cipherERKSt8functionIFbvEE");
std::unique_ptr<tr::HandshakingCipher> scripted_cipher(const std::function<bool()>&) {
    return std::make_unique<wiredtest::FakeHandshakeCipher>();
}
