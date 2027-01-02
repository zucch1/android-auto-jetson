// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/audio/AudioSinkFactory.hpp"
#include "../../src/helper/crypto_adapter/Crypto.hpp"
#include "../../src/transport/tls_adapter/TlsRecordCodec.hpp"
#include "../../tools/wireless-receiver/IdrGate.hpp"
#include "../../tools/wireless-receiver/Runtime.hpp"
#include "../session/Fakes.hpp"
#include "../video_socket/pair.hpp"
#include "../wired_e2e/harness.hpp"

#include <aa/app/AvAudioRegistration.hpp>
#include <aa/app/WirelessReceiver.hpp>
#include <aa/audio/AudioRenderWorker.hpp>
#include <aa/audio/AudioRouter.hpp>
#include <aa/audio/AudioTelemetry.hpp>
#include <aa/diagnostics/StdoutLog.hpp>
#include <aa/helper/BusClient.hpp>
#include <aa/helper/BusService.hpp>
#include <aa/ipc/ControlBusClient.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/InputSocket.hpp>
#include <aa/ipc/VideoSocket.hpp>
#include <aa/protocol/InputReport.hpp>
#include <aa/protocol/Messages.hpp>
#include <aa/protocol/Sensors.hpp>
#include <aa/protocol/WifiProjection.hpp>
#include <aa/session/Clock.hpp>
#include <aa/transport/Framing.hpp>
#include <aa/transport/TcpTransport.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include <aa/trust/Store.hpp>

#include "../dbus/Audiod.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <poll.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace {

namespace app = aa::app;
namespace audio = aa::audio;
namespace diag = aa::diagnostics;
namespace helper = aa::helper;
namespace ipc = aa::ipc;
namespace proto = aa::protocol;
namespace ss = aa::session;
namespace tr = aa::transport;
namespace wr = aa::wireless_receiver;

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

std::vector<std::byte> av_data_msg(std::uint64_t peer_timestamp,
                                   const std::vector<std::byte>& media) {
    std::vector<std::byte> payload{std::byte{0}, std::byte{0}};
    for (int shift = 56; shift >= 0; shift -= 8) {
        payload.push_back(static_cast<std::byte>((peer_timestamp >> shift) & 0xffU));
    }
    payload.insert(payload.end(), media.begin(), media.end());
    return payload;
}

std::vector<std::byte> pcm_50ms() {
    return std::vector<std::byte>(9600, std::byte{0x40});
}

void maybe_dump_jsonl(const std::string& tag, const std::string& text) {
    const char* path = std::getenv("AA_TEST_JSONL_OUT");
    if (!path || !*path) return;
    std::ofstream out(std::string{path} + "." + tag, std::ios::app);
    out << text;
}

struct SinkGate final {
    std::mutex mutex;
    std::condition_variable cv;
    bool block_first_write{false};
    bool released{false};
    bool fail_first_write{false};
    bool populate_playback_slot{false};
    std::size_t writes_entered{0};
    std::size_t writes_completed{0};
    std::size_t sinks_opened{0};

    void release() {
        std::lock_guard lock(mutex);
        released = true;
        cv.notify_all();
    }

    bool wait_entered(std::size_t count,
                      std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return writes_entered >= count; });
    }
};

class GatedSink final : public audio::detail::ObservedAudioSink {
public:
    explicit GatedSink(std::shared_ptr<SinkGate> gate) : gate_(std::move(gate)) {}

    aa::core::Result<void> write(const audio::MixedChunk&) override {
        std::unique_lock lock(gate_->mutex);
        const std::size_t index = ++gate_->writes_entered;
        gate_->cv.notify_all();
        if (index == 1 && gate_->block_first_write) {
            if (!gate_->cv.wait_for(lock, std::chrono::seconds{5},
                                    [&] { return gate_->released; })) {
                return aa::Error{aa::ErrorCode::timeout};
            }
        }
        if (index == 1 && gate_->fail_first_write) {
            return aa::Error{aa::ErrorCode::timeout};
        }
        ++gate_->writes_completed;
        if (gate_->populate_playback_slot) {
            last_slot_ = aa::core::Nanoseconds{
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    Clock::now().time_since_epoch())
                    .count() +
                5'000'000LL};
        }
        gate_->cv.notify_all();
        return {};
    }

    aa::core::Result<void> drain(aa::core::Milliseconds) override { return {}; }
    [[nodiscard]] audio::SinkProbeStats probe_stats() const override { return {}; }
    [[nodiscard]] audio::RenderBarrierStats render_stats() const override { return {}; }
    [[nodiscard]] std::optional<aa::core::Nanoseconds> last_playback_slot() const override {
        std::lock_guard lock(gate_->mutex);
        return last_slot_;
    }

private:
    std::shared_ptr<SinkGate> gate_;
    std::optional<aa::core::Nanoseconds> last_slot_{};
};

audio::AudioRenderWorker::OpenRouter make_gated_router(const std::shared_ptr<SinkGate>& gate) {
    return [gate](const audio::RouterConfig& config) {
        {
            std::lock_guard lock(gate->mutex);
            ++gate->sinks_opened;
            gate->cv.notify_all();
        }
        return audio::detail::open_router_with_sink_for_test(
            config, std::make_unique<GatedSink>(gate));
    };
}

struct StdoutCapture final {
    bool active{false};
    StdoutCapture() {
        testing::internal::CaptureStdout();
        active = true;
    }
    ~StdoutCapture() {
        if (active) {
            (void)testing::internal::GetCapturedStdout();
        }
    }
    std::string stop() {
        active = false;
        return testing::internal::GetCapturedStdout();
    }
    StdoutCapture(const StdoutCapture&) = delete;
    StdoutCapture& operator=(const StdoutCapture&) = delete;
};

struct TempDir final {
    std::filesystem::path path;
    TempDir() {
        char buf[] = "/tmp/aa-wr-XXXXXX";
        char* created = ::mkdtemp(buf);
        EXPECT_NE(created, nullptr);
        if (created) path = created;
    }
    ~TempDir() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

class FakeHelperBackend final : public helper::Backend {
public:
    explicit FakeHelperBackend(std::uint16_t port) : port_(port) {}

    aa::core::Result<helper::State> apply(helper::Action action, std::uint32_t) override {
        std::lock_guard lock(mutex_);
        if (action == helper::Action::acquire_ap) {
            ap_active_ = true;
            return helper::State::active;
        }
        if (action == helper::Action::release_ap) {
            ap_active_ = false;
            return helper::State::unavailable;
        }
        if (action == helper::Action::ap_status) {
            return ap_active_ ? helper::State::active : helper::State::inactive;
        }
        return helper::State::active;
    }
    helper::ApBaseline ap_baseline() override {
        std::lock_guard lock(mutex_);
        ++baseline_calls_;
        if (ap_active_) return helper::ApBaseline::pending;
        if (pending_baselines_ > 0) {
            --pending_baselines_;
            return helper::ApBaseline::pending;
        }
        return helper::ApBaseline::clean;
    }
    void set_phone_absent(bool absent) {
        std::lock_guard lock(mutex_);
        phone_absent_ = absent;
    }
    void set_pending_baselines(int count) {
        std::lock_guard lock(mutex_);
        pending_baselines_ = count;
    }
    std::size_t baseline_calls() const {
        std::lock_guard lock(mutex_);
        return baseline_calls_;
    }
    void cleanup() noexcept override {
        std::lock_guard lock(mutex_);
        ap_active_ = false;
    }
    aa::core::Result<helper::ObservedPeer> observe() override {
        std::lock_guard lock(mutex_);
        return peer();
    }
    aa::core::Result<helper::State> reconnect_peer(std::uint64_t) override {
        std::lock_guard lock(mutex_);
        ++handle_;
        ++reconnect_calls_;
        listening_ready_ = false;
        return helper::State::active;
    }
    aa::core::Result<helper::ObservedPeer> handoff() override {
        std::lock_guard lock(mutex_);
        if (phone_absent_) return aa::Error{aa::ErrorCode::helper_rejected};
        return peer();
    }
    aa::core::Result<void> authorize_handoff(std::uint64_t handle, bool allow, bool ready) override {
        std::lock_guard lock(mutex_);
        if (allow && ready && handle == handle_) {
            listening_ready_ = true;
            ++authorized_count_;
            cv_.notify_all();
        } else if (!allow) {
            listening_ready_ = false;
        }
        return {};
    }
    aa::core::Result<helper::ApSnapshot> ap_snapshot() override {
        return helper::ApSnapshot{
            {"fixture", "fixture-pass", "12:34:56:78:9a:bd", "127.0.0.1", port_, 1}};
    }
    bool snapshot_current(std::uint64_t epoch) override { return epoch == 1; }
    bool with_snapshot(std::uint64_t epoch, const std::function<void()>& send) override {
        if (epoch != 1) return false;
        send();
        return true;
    }

    bool wait_authorized(std::size_t min_count,
                         std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [&] {
            return listening_ready_ && authorized_count_ >= min_count;
        });
    }

    std::size_t reconnect_calls() const {
        std::lock_guard lock(mutex_);
        return reconnect_calls_;
    }

private:
    helper::ObservedPeer peer() const { return {handle_, {"12:34:56:78:9A:BC", "12:34:56:78:9A:BD"}}; }

    std::uint16_t port_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::uint64_t handle_{100};
    std::size_t authorized_count_{0};
    std::size_t reconnect_calls_{0};
    std::size_t baseline_calls_{0};
    int pending_baselines_{0};
    bool phone_absent_{false};
    bool listening_ready_{false};
    bool ap_active_{false};
};

struct PhonePeer final {
    std::vector<proto::SensorKind> advertised_sensors;
    std::optional<proto::TouchscreenSize> touchscreen{};
    std::vector<proto::VideoProfile> offered_video;
    using Codec = tr::tls_adapter::TlsRecordCodec;

    std::unique_ptr<tr::TcpTransport> tcp;
    Codec cipher{
        aa::tls::Policy{[] { return true; }, aa::tls::Mode::encryption_only_compatibility},
        Codec::Role::server};
    tr::MessageReassembler reassembler{&cipher, tr::PlaintextAfterHandshake::allow};

    static aa::core::Result<std::unique_ptr<PhonePeer>> connect(std::uint16_t port) {
        auto transport = tr::TcpTransport::connect("127.0.0.1", port);
        if (!transport) return transport.error();
        auto peer = std::make_unique<PhonePeer>();
        peer->tcp = std::move(transport).value();
        peer->tcp->set_io_deadline(Clock::now() + 5s);
        return peer;
    }

    aa::core::Result<void> send_msg(std::uint8_t channel, std::vector<std::byte> payload,
                                    bool encrypted = true) {
        auto frames = tr::encode_message(
            {channel, tr::MessageKind::specific, std::move(payload)},
            encrypted ? tr::Encryption::encrypted : tr::Encryption::plain,
            encrypted ? &cipher : nullptr);
        if (!frames) return frames.error();
        for (const auto& frame : frames.value()) {
            auto sent = tcp->send(frame);
            if (!sent) return sent.error();
        }
        return {};
    }

    aa::core::Result<tr::Message> recv_msg(std::chrono::milliseconds timeout = 5s) {
        tcp->set_io_deadline(Clock::now() + timeout);
        for (;;) {
            auto frame = tcp->receive();
            if (!frame) return frame.error();
            auto msg = reassembler.push(frame.value());
            if (!msg) return msg.error();
            if (msg.value()) return std::move(*msg.value());
        }
    }

    void handshake_and_open_av(std::int32_t audio_session_id = -7, bool start_video = true,
                               bool expect_native_navigation = false) {
        tr::MessageReassembler plain_reassembler{nullptr, tr::PlaintextAfterHandshake::allow};
        auto recv_plain = [&]() -> aa::core::Result<tr::Message> {
            tcp->set_io_deadline(Clock::now() + 5s);
            for (;;) {
                auto frame = tcp->receive();
                if (!frame) return frame.error();
                auto msg = plain_reassembler.push(frame.value());
                if (!msg) return msg.error();
                if (msg.value()) return std::move(*msg.value());
            }
        };

        auto version = recv_plain();
        ASSERT_TRUE(version);
        ASSERT_TRUE(proto::decode_version_request(version.value().payload));
        ASSERT_TRUE(send_msg(0, proto::encode(proto::VersionResponse{1, 6, 0}).value(), false));

        bool authenticated = false;
        for (int round = 0; round < 16 && !authenticated; ++round) {
            auto msg = recv_plain();
            ASSERT_TRUE(msg);
            if (auto auth = proto::decode_auth_complete(msg.value().payload); auth) {
                ASSERT_TRUE(cipher.is_active());
                authenticated = true;
            } else {
                auto ssl = proto::decode_encapsulated_ssl(msg.value().payload);
                ASSERT_TRUE(ssl);
                cipher.give_handshake(ssl.value().bytes);
                ASSERT_TRUE(cipher.step_handshake());
                auto output = cipher.take_handshake();
                if (!output.empty()) {
                    ASSERT_TRUE(
                        send_msg(0, proto::encode(proto::EncapsulatedSsl{std::move(output)}).value(),
                                 false));
                }
            }
        }
        ASSERT_TRUE(authenticated);
        if (expect_native_navigation) {
            const auto focus = recv_msg();
            ASSERT_TRUE(focus);
            EXPECT_EQ(focus.value().channel, 0U);
            EXPECT_EQ(focus.value().payload, (std::vector<std::byte>{
                std::byte{0}, std::byte{14}, std::byte{8}, std::byte{1}}));
        }

        ASSERT_TRUE(send_msg(0, {std::byte{0x00}, std::byte{0x05}}));
        auto discovery = recv_msg();
        ASSERT_TRUE(discovery);
        auto services = proto::decode_service_discovery_response(discovery.value().payload);
        ASSERT_TRUE(services);
        ASSERT_GE(services.value().services.size(), 4U);
        for (const auto& service : services.value().services) {
            if (const auto* sensors = std::get_if<proto::SensorConfiguration>(&service.configuration)) {
                advertised_sensors = sensors->kinds;
            }
            if (const auto* input = std::get_if<proto::ButtonConfiguration>(&service.configuration)) {
                touchscreen = input->touchscreen;
            }
            if (const auto* video = std::get_if<proto::VideoConfiguration>(&service.configuration)) {
                offered_video = video->profiles;
            }
        }

        // Open wifi_projection (73) and request credentials so bootstrap completes.
        ASSERT_TRUE(
            send_msg(0, proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{73}}).value()));
        auto open_wifi = recv_msg();
        ASSERT_TRUE(open_wifi);
        ASSERT_TRUE(send_msg(73, {std::byte{0x80}, std::byte{0x01}}));
        auto creds = recv_msg();
        ASSERT_TRUE(creds);
        EXPECT_EQ(creds.value().channel, 73U);

        // Open video (99) and media_audio (100).
        ASSERT_TRUE(
            send_msg(0, proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{99}}).value()));
        ASSERT_TRUE(recv_msg());
        ASSERT_TRUE(
            send_msg(0, proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{100}}).value()));
        ASSERT_TRUE(recv_msg());

        // Ping once so WirelessLink promotes session from negotiating -> active.
        ASSERT_TRUE(send_msg(0, proto::encode(proto::PingRequest{1, false, {}}).value()));
        auto ping = recv_msg();
        ASSERT_TRUE(ping);

        // Setup & start video (99) + media_audio (100), draining setup replies.
        ASSERT_TRUE(send_msg(99, proto::encode(proto::AvSinkSetup{proto::AvSinkCodec::h264}).value()));
        ASSERT_TRUE(recv_msg()); // AvSinkReady
        ASSERT_TRUE(recv_msg()); // VideoFocusNotification
        if (start_video) {
            ASSERT_TRUE(send_msg(99, proto::encode(proto::AvSinkStart{1, 0}).value()));
        }

        ASSERT_TRUE(send_msg(100, proto::encode(proto::AvSinkSetup{}).value()));
        ASSERT_TRUE(recv_msg()); // AvSinkReady
        ASSERT_TRUE(send_msg(100, proto::encode(proto::AvSinkStart{audio_session_id, 0}).value()));
    }

    aa::core::Result<void> wait_audio_ack(std::int32_t session_id,
                                          std::chrono::milliseconds timeout = 5s) {
        const auto expected = proto::encode_av_sink_ack(session_id).value();
        const auto deadline = Clock::now() + timeout;
        while (Clock::now() < deadline) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - Clock::now());
            auto msg = recv_msg(std::max(1ms, remaining));
            if (!msg) return msg.error();
            if (msg.value().channel == 100U && msg.value().payload == expected) {
                return {};
            }
        }
        return aa::Error{aa::ErrorCode::timeout};
    }

    void close() {
        if (tcp) tcp->close();
    }
};

struct RuntimeFixture final {
    TempDir dir;
    // Set before start() to keep the sockets across two fixtures (a receiver restart).
    std::filesystem::path socket_dir{};
    [[nodiscard]] std::filesystem::path sockets() const {
        return socket_dir.empty() ? dir.path : socket_dir;
    }
    std::uint16_t port{0};
    aa::trust::ApprovedPhoneStore store{dir.path / "approved-phones.json"};
    aa::trust::TransportIdentity identity{
        aa::trust::WirelessIdentity{"12:34:56:78:9A:BC", "12:34:56:78:9A:BD"}};
    std::unique_ptr<FakeHelperBackend> backend;
    std::optional<helper::BusService> helper_bus;
    std::jthread helper_pump;
    std::unique_ptr<helper::BusClient> helper_client;
    std::shared_ptr<SinkGate> gate{std::make_shared<SinkGate>()};
    audio::AudioRenderWorker::OpenRouter custom_open{};
    std::unique_ptr<audio::AudioRenderWorker> audio_worker;
    std::unique_ptr<wr::DiagnosticOutput> diag_out;
    std::unique_ptr<aa::diagnostics::Diagnostics> diagnostics;
    ss::SteadyClock clock;
    aa::trust::SteadyClock trust_clock;
    std::unique_ptr<aa::trust::PairingPolicy> phones;
    // Serves the bus instead of `phones`, without the helper, when a test sets it.
    ipc::PhoneDirectory* directory{};
    ipc::RandomPairingIdSource ids;
    std::optional<ipc::VideoSettings> video_settings;
    ipc::ProjectionPolicy video_policy{.ready = true};
    // SetDayNight / GetDayNight (#221) when a test sets it before start().
    std::optional<ipc::DayNightSettings> day_night;
    // The supervisor's runtime settings (#221) when a test sets them before start().
    std::optional<ipc::RuntimeSettings> runtime_settings;
    ipc::AudioControl audio_control;
    std::optional<aa::tools::ManagedAudio> handoff;
    std::unique_ptr<wr::Media> media;
    std::unique_ptr<app::WirelessReceiver> receiver;
    std::optional<wr::ManagedWifi> managed_wifi;
    std::optional<ipc::ControlBusService> bus;
    std::optional<ipc::VideoServer> video_server;
    std::optional<ipc::InputServer> input_server;
    std::optional<ipc::ControlBusClient> consumer_client;
    std::unique_ptr<wr::Runtime> runtime;
    std::thread runtime_thread;
    std::atomic<int> runtime_exit{-1};
    std::mutex state_mutex;
    std::condition_variable state_cv;
    bool session_live{false};
    bool session_active{false};
    bool session_degraded{false};
    // Set by a test: the runtime thread moves an active session to `degraded`
    // on its next turn, as WirelessLink does when admission ends (#204).
    std::atomic<bool> degrade_on_turn{false};
    // Projection mode's wired worker, for the bus's RequestIdrRecovery gate.
    struct FakeWired final {
        std::atomic<bool> up{false};
        bool running() { return up.load(); }
    } wired;
    aa::core::Nanoseconds audio_catch_up_watermark{0};
    // The #182 drift rules (lossless off, wireless's default before #230): for
    // tests of the withheld credit a blocked write causes without lossless
    // playout, which grants on receipt instead.
    bool drift_rules{false};
    // The phone's credit window (AudioCreditPolicy). 1 (stop-and-wait) unless a
    // test sets it; the wireless receiver's default is audio::kWirelessCreditWindow.
    std::uint32_t credit_window{1};
    std::chrono::milliseconds open_limit{audio::AudioRenderWorker::kDefaultOpenLimit};
    // Admit whichever approved phone the helper observes (reconnect_observed) instead of
    // naming `identity`, as the supervisor's wireless run does.
    bool admit_observed{false};
    bool managed_selection{false};
    bool use_managed_video{false};
    bool use_managed_audio{false}; // instead of the AudioRenderWorker
    bool diagnostic_timing{false};
    int pending_baselines{0};
    bool phone_absent{false};
    std::uint64_t initial_wifi_grant{0};
    std::chrono::milliseconds attempt_limit{15s};
    wr::ManagedVideoBroker managed_video_broker{};
    std::function<void()> on_mid_checkpoint{};
    std::function<void()> on_before_screen_gate_open{};
    std::function<Clock::time_point()> input_bind_clock{};
    std::function<std::uint64_t()> screen_token_source{};
    // The supervisor's keep predicate, set before start(): non-empty makes the run managed.
    std::function<bool(ipc::StateSnapshot, const std::optional<aa::trust::TransportIdentity>&)>
        keep_running{};

    void start(
        Clock::time_point deadline = Clock::now() + 20s,
        std::function<void(app::WiredSession&, bool in_poll)> on_before_audio_completions = {},
        std::function<void(app::WiredSession&, bool in_poll, const aa::core::Result<void>&)>
            on_after_audio_completions = {}) {
        wr::running.store(true);

        auto reservation = tr::TcpListener::listen("127.0.0.1", 0);
        ASSERT_TRUE(reservation);
        port = reservation.value()->port();
        ASSERT_GT(port, 1024U);
        reservation.value()->close();

        ASSERT_TRUE(store.load());
        ASSERT_TRUE(store.approve(identity));

        const int exe_fd = ::open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
        ASSERT_GE(exe_fd, 0);
        const auto digest = helper::crypto_adapter::hash_executable(
            exe_fd, Clock::now() + 2s);
        ::close(exe_fd);
        ASSERT_TRUE(digest);

        const char* dbus_addr = std::getenv("DBUS_SESSION_BUS_ADDRESS");
        ASSERT_NE(dbus_addr, nullptr);
        backend = std::make_unique<FakeHelperBackend>(port);
        backend->set_phone_absent(phone_absent);
        if (pending_baselines > 0) backend->set_pending_baselines(pending_baselines);
        auto helper_bus_res = helper::BusService::private_bus(
            dbus_addr, {::getuid(), digest.value()}, *backend);
        ASSERT_TRUE(helper_bus_res);
        helper_bus.emplace(std::move(helper_bus_res).value());
        helper_pump = std::jthread([this](const std::stop_token& stop) {
            while (!stop.stop_requested()) {
                if (!helper_bus->cycle()) break;
            }
        });

        auto client_res = helper::BusClient::private_bus_for_test(dbus_addr, store);
        ASSERT_TRUE(client_res);
        helper_client = std::move(client_res).value();

        auto audio_policy = wr::audio_config(audio::SinkBackend::pulse, audio_catch_up_watermark,
                             // Catch-up applies to the arrival model only.
                             audio_catch_up_watermark.count > 0 ? aa::core::Nanoseconds{0}
                                                                : audio::kWirelessPlayoutDepth);
        if (drift_rules) { audio_policy.playout.lossless = false; }
        if (!use_managed_audio) {
            audio_worker = std::make_unique<audio::AudioRenderWorker>(
                std::move(audio_policy),
                wr::audio_telemetry(diagnostic_timing),
                custom_open ? custom_open : make_gated_router(gate),
                audio::AudioRenderWorker::monotonic_now,
                audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout,
                audio::AudioCreditPolicy{credit_window}, open_limit);
            ASSERT_TRUE(audio_worker->ready());
            ASSERT_EQ(audio_worker->credit_window(), credit_window);
        }

        diag_out = std::make_unique<wr::DiagnosticOutput>(true);
        diagnostics = std::make_unique<aa::diagnostics::Diagnostics>(*diag_out);
        phones = std::make_unique<aa::trust::PairingPolicy>(store, trust_clock);
        if (use_managed_audio) {
            handoff.emplace(audio_control, audio::kWirelessCreditWindow, [](const std::string& line) { wr::log_line(line); });
            media = std::make_unique<wr::Media>(*handoff, aa::tools::kWirelessVideoCreditWindow, diagnostic_timing);
        } else {
            media = std::make_unique<wr::Media>(*audio_worker, aa::tools::kWirelessVideoCreditWindow,
                                                diagnostic_timing);
        }
        media->send = [this](proto::ChannelRole role, std::vector<std::byte> payload) {
            auto* session = receiver->session();
            return session ? session->send_channel_payload(role, std::move(payload))
                           : aa::core::Result<void>{aa::Error{aa::ErrorCode::transport_closed}};
        };

        auto link_cfg = media->config();
        if (video_settings) {
            video_policy.video = &*video_settings;
            link_cfg.video_offer = [this] { return video_settings->begin_phone(bus->service().viewport()); };
        }
        receiver = std::make_unique<app::WirelessReceiver>(
            app::WiredSessionDeps{store, clock, *diagnostics}, *helper_client,
            std::move(link_cfg));

        ipc::ControlServiceConfig control{ipc::current_uid(), true};
        if (managed_selection) {
            control.resource_mode = {ipc::ResourceMode::managed, "org.custom.TestConsumer"};
            control.resource_incarnation = 42;
            managed_wifi.emplace(*helper_client);
        }
        if (runtime_settings) video_policy.runtime = &*runtime_settings;
        auto bus_res = ipc::ControlBusService::start(
            control, {ids, directory ? *directory : *phones, directory ? nullptr : &receiver->confirmation(),
                                   wr::projection_idr_gate(*receiver, wired),
                                   (video_settings || managed_selection || runtime_settings) ? &video_policy : nullptr,
                                   {}, nullptr, false,
                                   day_night ? &*day_night : nullptr,
                                   managed_wifi ? &*managed_wifi : nullptr,
                                   handoff ? &audio_control : nullptr});
        ASSERT_TRUE(bus_res);
        bus = std::move(bus_res).value();
        if (screen_token_source) {
            bus->service().set_screen_token_source_for_test(screen_token_source);
        }

        const auto vsock = (sockets() / "v.sock").string();
        const auto isock = (sockets() / "i.sock").string();
        auto v_res = ipc::VideoServer::listen(
            ipc::VideoSocketPath{vsock}, ipc::VideoServerOptions{{}, ipc::current_uid(), use_managed_video});
        ASSERT_TRUE(v_res);
        video_server = std::move(v_res).value();

        auto i_res = ipc::InputServer::listen(
            ipc::InputSocketPath{isock}, ipc::InputServerOptions{ipc::current_uid()});
        ASSERT_TRUE(i_res);
        input_server = std::move(i_res).value();

        if (managed_selection) {
            auto& grants = *bus->service().resource_grants();
            for (const auto kind : ipc::kAllResources) {
                ASSERT_TRUE(grants.report_baseline_clean(*grants.pending_retire_fence(kind)));
            }
        }

        // Pump ControlBusService briefly so ControlBusClient can register & start projection.
        std::jthread bus_setup_pump([this](const std::stop_token& stop) {
            while (!stop.stop_requested()) {
                (void)bus->cycle(aa::core::Milliseconds{5});
            }
        });
        auto c_res = handoff ? ipc::ControlBusClient::connect(ipc::ControlBusClient::Signals::subscribe, true)
                             : ipc::ControlBusClient::connect();
        ASSERT_TRUE(c_res);
        consumer_client = std::move(c_res).value();
        ASSERT_TRUE(consumer_client->register_consumer(ipc::BusName{"org.custom.TestConsumer"}));
        if (managed_selection) {
            ASSERT_TRUE(consumer_client->resume_grants(42, 1));
            const auto wifi_grant = consumer_client->grant_resource(42, "wifi", 0, 0, {});
            ASSERT_TRUE(wifi_grant);
            initial_wifi_grant = wifi_grant.value();
            ASSERT_TRUE(consumer_client->grant_resource(42, "bluetooth", 0, 0, {}));
            ASSERT_TRUE(consumer_client->start_session(42, "wireless", store.phones().front().phone_id));
        } else {
            ASSERT_TRUE(consumer_client->start_projection());
        }
        bus_setup_pump.request_stop();
        bus_setup_pump.join();

        runtime = std::make_unique<wr::Runtime>(
            *receiver, *helper_client, *bus, *video_server, *input_server,
            *media, admit_observed ? std::nullopt : std::optional{identity}, deadline);
        runtime->keep_running = keep_running;
        runtime->attempt_limit = attempt_limit;
        if (managed_wifi) runtime->wifi = &*managed_wifi;
        if (use_managed_video) {
            managed_video_broker.set_serialized(managed_selection);
            runtime->managed_video = &managed_video_broker;
        }
        runtime->on_mid_checkpoint_for_test = on_mid_checkpoint;
        runtime->on_before_screen_gate_open_for_test = on_before_screen_gate_open;
        runtime->input_bind_clock_for_test = input_bind_clock;
        static const std::vector<proto::VideoProfile> offered_profiles{{1280, 720, 30}};
        runtime->offered_video_profiles = &offered_profiles;
        runtime->on_turn_for_test = [this](bool live) {
            auto* s = live ? receiver->session() : nullptr;
            if (s && s->state() == aa::session::State::active && degrade_on_turn.exchange(false)) {
                (void)s->apply(aa::session::Event::degrade);
            }
            const bool active = s && s->state() == aa::session::State::active && s->authenticated();
            std::lock_guard lock(state_mutex);
            session_live = live;
            session_active = active;
            session_degraded = s && s->state() == aa::session::State::degraded;
            state_cv.notify_all();
        };
        runtime->on_before_audio_completions_for_test = std::move(on_before_audio_completions);
        runtime->on_after_audio_completions_for_test = std::move(on_after_audio_completions);
        runtime_thread = std::thread([this] { runtime_exit.store(runtime->run()); });
    }

    bool wait_session_active(std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
        std::unique_lock lock(state_mutex);
        return state_cv.wait_for(lock, timeout, [&] { return session_active; });
    }

    void await_active(PhonePeer& peer) {
        std::int64_t ping = 100;
        const auto until = Clock::now() + 2s;
        while (Clock::now() < until && !wait_session_active(20ms)) {
            ASSERT_TRUE(peer.send_msg(0, proto::encode(proto::PingRequest{++ping, false, {}}).value()));
            ASSERT_TRUE(peer.recv_msg());
        }
        ASSERT_TRUE(wait_session_active(100ms));
    }

    bool wait_session_degraded(std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
        std::unique_lock lock(state_mutex);
        return state_cv.wait_for(lock, timeout, [&] { return session_degraded; });
    }

    int join_runtime() {
        if (runtime_thread.joinable()) runtime_thread.join();
        return runtime_exit.load();
    }

    int stop_and_join(std::chrono::milliseconds drain = 2s) {
        {
            std::unique_lock lock(state_mutex);
            (void)state_cv.wait_for(lock, drain, [&] { return !session_live; });
        }
        wr::running.store(false);
        return join_runtime();
    }

    ~RuntimeFixture() {
        wr::running.store(false);
        if (gate) gate->release();
        if (runtime_thread.joinable()) runtime_thread.join();
        consumer_client.reset();
        if (bus) bus->close();
        bus.reset();
        managed_wifi.reset();
        receiver.reset();
        helper_client.reset();
        helper_pump.request_stop();
        helper_pump.join();
        helper_bus.reset();
    }
};

class SyncRouterAudioSink final : public proto::MessageSink {
public:
    explicit SyncRouterAudioSink(audio::AudioRouter& router) : router_(router) {}
    aa::core::Result<void> on_message(const proto::MessageView& message) override {
        if (auto submitted = router_.submit(message); !submitted) return submitted.error();
        return router_.pump();
    }
private:
    audio::AudioRouter& router_;
};

TEST(WirelessAudioRuntime, QuietTcpLinkDefersAudioCompletionAtFiveMsCadence) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    std::chrono::milliseconds ack_latency{9999};
    {
        RuntimeFixture f;
        f.gate->block_first_write = true;
        f.gate->populate_playback_slot = true;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 15s));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(phone->wait_audio_ack(-7));
        ASSERT_TRUE(f.gate->wait_entered(1));

        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(phone->wait_audio_ack(-7));

        // Chunk 3 exceeds the 19200-byte per-slot envelope so credit is deferred.
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'100'000'000ULL, pcm_50ms())));
        {
            std::unique_lock lock(f.gate->mutex);
            (void)f.gate->cv.wait_for(lock, 40ms, [] { return false; });
        }

        // TCP link is now completely idle while audio.outstanding() == true.
        // Release write 1 and verify ACK 3 completes on the 5 ms TcpIo cadence (< 15 ms).
        const auto t0 = Clock::now();
        f.gate->release();
        ASSERT_TRUE(phone->wait_audio_ack(-7, 2s));
        ack_latency = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);

        ASSERT_TRUE(f.audio_worker->wait_idle(Clock::now() + 2s));
        {
            std::unique_lock lock(f.gate->mutex);
            ASSERT_TRUE(
                f.gate->cv.wait_for(lock, 2s, [&] { return f.gate->writes_completed >= 3U; }));
        }

        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("quiet_5ms", output);

    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_LT(ack_latency.count(), 15) << "ack_latency_ms=" << ack_latency.count();
    EXPECT_NE(output.find("\"event\":\"audio_write_completed\""), std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"media_timing\""), std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
}

TEST(WirelessAudioRuntime, NavigationWriteFailureRetiresOnlyTheWirelessLink) {
    std::atomic<bool> inject{false};
    std::atomic<bool> armed{false};
    RuntimeFixture f;
    ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s, [&](app::WiredSession& session, bool in_poll) {
        if (in_poll && inject.exchange(false)) {
            session.fail_next_send_for_test(aa::Error{aa::ErrorCode::transport_io});
            armed.store(true);
        }
    }));
    ASSERT_TRUE(f.backend->wait_authorized(1));
    auto first = PhonePeer::connect(f.port);
    ASSERT_TRUE(first);
    ASSERT_NO_FATAL_FAILURE(first.value()->handshake_and_open_av());
    ASSERT_NO_FATAL_FAILURE(f.await_active(*first.value()));
    const std::vector<std::byte> request{std::byte{0}, std::byte{13}, std::byte{8}, std::byte{2}};
    ASSERT_TRUE(first.value()->send_msg(0, request));
    const auto granted = first.value()->recv_msg();
    ASSERT_TRUE(granted);
    EXPECT_EQ(granted.value().payload, (std::vector<std::byte>{
        std::byte{0}, std::byte{14}, std::byte{8}, std::byte{2}}));
    const auto before = f.consumer_client->get_navigation_focus();
    ASSERT_TRUE(before);
    ASSERT_EQ(before.value().at("phone_request"), "request");

    // Keep TCP open and quiet. Only the live policy write fails during
    // the receive checkpoint, so a peer disconnect cannot cause the retry.
    inject.store(true);
    const auto until = Clock::now() + 2s;
    while (!armed.load() && Clock::now() < until) std::this_thread::sleep_for(2ms);
    ASSERT_TRUE(armed.load());
    ASSERT_TRUE(f.consumer_client->set_navigation_focus("head_unit"));
    ASSERT_TRUE(f.backend->wait_authorized(2));
    ASSERT_TRUE(wr::running.load());
    const auto retired = f.consumer_client->get_navigation_focus();
    ASSERT_TRUE(retired);
    EXPECT_EQ(retired.value().at("phone_request"), "none");
    EXPECT_NE(retired.value().at("sequence"), before.value().at("sequence"));
    EXPECT_EQ(retired.value().at("holder"), "head_unit");
    first.value()->close();

    auto second = PhonePeer::connect(f.port);
    ASSERT_TRUE(second);
    ASSERT_NO_FATAL_FAILURE(second.value()->handshake_and_open_av(-8, true, true));
    ASSERT_NO_FATAL_FAILURE(f.await_active(*second.value()));
    ASSERT_TRUE(f.consumer_client->set_navigation_focus("phone"));
    const auto restored = second.value()->recv_msg();
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored.value().payload, granted.value().payload);
    ASSERT_TRUE(f.consumer_client->stop_projection());
    second.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

// #90: SIGTERM while an approval is being written. The bus stays up until the
// consumer has the result.
TEST(WirelessAudioRuntime, StopReportsAnApprovalThatIsStillBeingWritten) {
    struct Saving final : ipc::PhoneDirectory {
        std::atomic<bool> written{false};
        aa::core::Result<void> forget(aa::core::PhoneId) override { return aa::Error{aa::ErrorCode::trust_unknown_phone}; }
        aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override { return {}; }
        aa::core::Result<void> validate_pairing(aa::core::PairingRequestId) override { return {}; }
        aa::core::Result<aa::core::PhoneId> pairing_confirmed(aa::core::PairingRequestId) override { return poll_approval(); }
        aa::core::Result<aa::core::PhoneId> poll_approval() override {
            if (!written) return aa::Error{aa::ErrorCode::trust_approval_pending};
            return aa::core::PhoneId{7};
        }
        void pairing_cancelled(aa::core::PairingRequestId) override {}
        std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
        std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override { return {}; }
    } saving;
    RuntimeFixture f;
    f.directory = &saving;
    ASSERT_NO_FATAL_FAILURE(f.start());
    const auto id = f.consumer_client->request_add_phone();
    ASSERT_TRUE(id);
    const auto confirmed = f.consumer_client->confirm_phone_pairing(id.value());
    ASSERT_FALSE(confirmed);
    ASSERT_EQ(confirmed.error().code(), aa::ErrorCode::trust_approval_pending);
    wr::running.store(false);
    std::this_thread::sleep_for(500ms);
    const auto during = f.consumer_client->pairing_outcome(id.value());
    ASSERT_TRUE(during) << "the registration ended before the write did";
    EXPECT_EQ(during.value(), "pending");
    saving.written = true;
    std::this_thread::sleep_for(300ms);
    const auto after = f.consumer_client->pairing_outcome(id.value());
    ASSERT_TRUE(after);
    EXPECT_EQ(after.value(), "approved");
    EXPECT_EQ(f.join_runtime(), 0);
}

TEST(WirelessAudioRuntime, ManagedSleepEndsLiveSessionWithGoodbye) {
    RuntimeFixture f;
    f.managed_selection = true;
    f.video_policy.active_transport = ipc::ProjectionTransport::wireless;
    f.keep_running = [&f](auto, const auto&) { return f.bus->service().selected_session().has_value(); };
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    ASSERT_NO_FATAL_FAILURE(f.await_active(*phone.value()));

    const auto sleep = f.consumer_client->release_all(42, 2000, "sleep");
    ASSERT_TRUE(sleep);
    EXPECT_EQ(sleep.value().at("outcome"), "revoking");
    EXPECT_EQ(sleep.value().at("revoking"), "wifi,transport");
    const auto goodbye = phone.value()->recv_msg();
    ASSERT_TRUE(goodbye);
    EXPECT_EQ(goodbye.value().payload, proto::encode(proto::ByeByeRequest{
        proto::ByeByeReason::user_selection}).value());
    EXPECT_EQ(f.join_runtime(), 0);
    EXPECT_EQ(f.backend->reconnect_calls(), 1U);
    // Mirror the supervisor after run_wireless returns. A clean helper
    // baseline is still needed after the transport has stopped.
    f.video_policy.active_transport.reset();
    auto& grants = *f.bus->service().resource_grants();
    ASSERT_TRUE(grants.barrier_raised());
    const auto until = Clock::now() + 3s;
    while (grants.pending_retire_fence(ipc::ResourceKind::wifi) && Clock::now() < until) {
        f.managed_wifi->poll(grants);
        std::this_thread::sleep_for(5ms);
    }
    const auto status = f.bus->service().get_resources(f.consumer_client->unique_name());
    ASSERT_TRUE(status);
    EXPECT_EQ(status.value().at("barrier.outcome"), "released");
}

TEST(WirelessAudioRuntime, ManagedSleepCancelsPendingBaselineRetry) {
    RuntimeFixture f;
    f.managed_selection = true;
    f.pending_baselines = 100;
    f.keep_running = [&f](auto, const auto&) { return f.bus->service().selected_session().has_value(); };
    ASSERT_NO_FATAL_FAILURE(f.start());
    const auto until = Clock::now() + 3s;
    while (f.backend->baseline_calls() < 2 && Clock::now() < until) std::this_thread::sleep_for(5ms);
    ASSERT_GE(f.backend->baseline_calls(), 2U);
    ASSERT_TRUE(f.consumer_client->release_all(42, 2000, "sleep"));
    EXPECT_EQ(f.join_runtime(), 0);
    EXPECT_EQ(f.backend->reconnect_calls(), 1U);
    EXPECT_TRUE(f.bus->service().resource_grants()->barrier_raised());
}

TEST(WirelessAudioRuntime, ManagedLinkLossReturnsToSupervisorWithoutReadmission) {
    RuntimeFixture f;
    f.managed_selection = true;
    f.keep_running = [](auto, const auto&) { return true; };
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    ASSERT_NO_FATAL_FAILURE(f.await_active(*phone.value()));

    // Leave the helper and approval intact. A standalone run reconnects here.
    phone.value()->close();
    const auto until = Clock::now() + 3s;
    while (f.runtime_exit.load() < 0 && f.backend->reconnect_calls() == 1 && Clock::now() < until) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(f.backend->reconnect_calls(), 1U);
    ASSERT_EQ(f.runtime_exit.load(), 0);
    EXPECT_TRUE(wr::running.load());
}

TEST(WirelessAudioRuntime, ManagedNamedStartRetriesPendingBaselineAndKeepsGrant) {
    RuntimeFixture f;
    f.managed_selection = true;
    f.pending_baselines = 2;
    f.keep_running = [](auto, const auto&) { return true; };
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_GT(f.initial_wifi_grant, 0U);
    ASSERT_TRUE(f.backend->wait_authorized(1));
    EXPECT_EQ(f.backend->reconnect_calls(), 1U);
    EXPECT_GE(f.backend->baseline_calls(), 3U);

    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    ASSERT_NO_FATAL_FAILURE(f.await_active(*phone.value()));

    const auto resources = f.consumer_client->get_resources();
    ASSERT_TRUE(resources);
    EXPECT_EQ(resources.value().at("wifi.state"), "active");
    EXPECT_EQ(resources.value().at("wifi.grant"), std::to_string(f.initial_wifi_grant));

    phone.value()->close();
    const auto until = Clock::now() + 3s;
    while (f.runtime_exit.load() < 0 && Clock::now() < until) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(f.backend->reconnect_calls(), 1U);
    ASSERT_EQ(f.runtime_exit.load(), 0);
}

// --- Managed sound (docs/audio-handoff.md §11 PR 3) --------------------------
// The real Runtime, a phone over TCP and TLS, and infotainment's `audiod`.
struct ManagedSound {
    static constexpr std::uint64_t kCore = 42;
    static constexpr std::uint32_t kFrames = 2048;
    static constexpr std::size_t kWindow = audio::kWirelessCreditWindow;
    RuntimeFixture f;
    std::unique_ptr<PhonePeer> phone;
    std::int32_t stream{-7};
    std::size_t outstanding{}, credited{}, old_credits{}, deliveries{};
    std::vector<ipc::audio::Byte> said;
    std::vector<std::pair<std::uint32_t, bool>> focus;
    std::uint64_t grant{}, session{};
    std::int64_t last_ping{1000};
    std::array<std::size_t, 256> acks{}; // for the other channels
    std::function<void(app::WiredSession&, bool)> before_service{}; // on the receiver's thread

    void start() {
        f.managed_selection = f.use_managed_audio = true;
        f.video_policy.active_transport = ipc::ProjectionTransport::wireless;
        f.keep_running = [this](auto, const auto&) { return f.bus->service().selected_session().has_value(); };
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 40s, before_service));
        ASSERT_TRUE(f.backend->wait_authorized(1));
        auto connected = PhonePeer::connect(f.port);
        ASSERT_TRUE(connected);
        phone = std::move(connected).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(stream));
        ASSERT_NO_FATAL_FAILURE(f.await_active(*phone));
        session = std::stoull(resources().at("audio.session"));
        ASSERT_GT(session, 0U);
    }
    ~ManagedSound() { EXPECT_EQ(f.gate->sinks_opened, 0U) << "AA opened a sound output"; }

    std::map<std::string, std::string> resources() {
        auto state = f.consumer_client->get_resources();
        EXPECT_TRUE(state);
        return state ? state.value() : std::map<std::string, std::string>{};
    }
    std::map<std::string, std::string> totals(std::uint64_t number) {
        auto state = f.consumer_client->get_grant(kCore, "audio", number);
        EXPECT_TRUE(state);
        return state ? state.value() : std::map<std::string, std::string>{};
    }
    void take_grant(std::uint64_t replaces = 0) {
        const auto number = f.consumer_client->grant_resource(
            kCore, "audio", 0, replaces, {{"capacity_ms", "2000"}, {"idle_hold_ms", "120"}});
        ASSERT_TRUE(number);
        grant = number.value();
    }
    ipc::test::Audiod attach() {
        auto endpoint = f.consumer_client->open_audio(kCore, grant, session, 3, 4096);
        EXPECT_TRUE(endpoint);
        ipc::test::Audiod audiod{endpoint ? endpoint.value() : ipc::AudioEndpoint{}, kCore, grant, session};
        EXPECT_TRUE(audiod.attach());
        EXPECT_TRUE(until([&] { return resources().at("audio.state") == "active"; }));
        return audiod;
    }
    // Takes all that the receiver has sent, up to its answer to a ping. (A
    // receive that times out closes the phone's link.)
    void hear() {
        const auto id = ++last_ping;
        ASSERT_TRUE(tell(0, proto::encode(proto::PingRequest{id, false, {}}).value()));
        for (bool answered = false; !answered;) {
            const auto got = phone->recv_msg(5s);
            ASSERT_TRUE(got) << "the receiver went quiet";
            const auto& message = got.value();
            if (message.channel == 100) {
                if (message.payload == proto::encode_av_sink_ack(stream).value()) {
                    ASSERT_GT(outstanding, 0U) << "a credit came back twice";
                    --outstanding;
                    ++credited;
                } else {
                    ++old_credits;
                }
            } else if (message.channel == 0 && message.payload.size() > 2 && message.payload[1] == std::byte{19}) {
                focus.emplace_back(static_cast<std::uint32_t>(message.payload[3]),
                                   message.payload.size() > 5 && message.payload[5] == std::byte{1});
            } else if (message.channel != 0) {
                acks[message.channel] += message.payload.size() > 1 && message.payload[0] == std::byte{0x80} &&
                                         message.payload[1] == std::byte{4};
            } else {
                const auto pong = proto::decode_ping_response(message.payload);
                answered = pong && pong.value().timestamp == id;
            }
        }
    }
    aa::core::Result<void> tell(std::uint8_t channel, std::vector<std::byte> payload) {
        phone->tcp->set_io_deadline(Clock::now() + 5s);
        return phone->send_msg(channel, std::move(payload));
    }
    bool speak(std::uint32_t frames = kFrames) {
        if (outstanding >= kWindow) return false;
        std::vector<std::byte> pcm(std::size_t{frames} * 4);
        for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<std::byte>(deliveries * 31 + i * 7);
        const auto us = 1'000'000 + said.size() / 4 * 1'000'000 / 48'000;
        for (const auto byte : pcm) said.push_back(static_cast<ipc::audio::Byte>(byte));
        EXPECT_TRUE(tell(100, av_data_msg(us, pcm)));
        ++outstanding;
        ++deliveries;
        return true;
    }
    // As many as the phone gets credits for, up to `count`.
    void speak_all(std::size_t count, std::chrono::milliseconds limit = 3s) {
        const auto until_time = Clock::now() + limit;
        while (count && Clock::now() < until_time) {
            if (speak()) --count;
            else ASSERT_NO_FATAL_FAILURE(hear());
        }
        EXPECT_EQ(count, 0U);
    }
    bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = 3s) {
        for (const auto end = Clock::now() + limit; Clock::now() < end; std::this_thread::sleep_for(2ms))
            if (done()) return true;
        return done();
    }
    // The phone link and the control bus both answer, and soon.
    void expect_responsive() {
        const auto asked = Clock::now();
        (void)resources();
        EXPECT_LT(Clock::now() - asked, 250ms) << "the control bus was held up";
        const auto pinged = Clock::now();
        ASSERT_NO_FATAL_FAILURE(hear());
        EXPECT_LT(Clock::now() - pinged, 250ms) << "the phone session was held up";
    }
    bool revoke(std::uint32_t deadline = 5000) {
        return f.consumer_client->revoke_resource(kCore, "audio", grant, deadline, "other_app").has_value();
    }
    aa::core::Result<void> confirm(std::string_view proof = "cancelled") {
        return f.consumer_client->confirm_audio_retired(kCore, grant, session, proof);
    }
    static std::uint64_t number(const std::map<std::string, std::string>& map, const std::string& key) {
        return std::stoull(map.at(key));
    }
    // §6.1 for media: nothing is held and every frame has one result.
    void expect_balanced(const std::map<std::string, std::string>& t, std::uint64_t submitted) {
        EXPECT_EQ(number(t, "media.submitted"), submitted);
        EXPECT_EQ(number(t, "media.held"), 0U);
        EXPECT_EQ(number(t, "media.presented") + number(t, "media.output_lost") + number(t, "media.unreported") +
                      number(t, "media.aa_cancel") + number(t, "media.output_cancel"), submitted);
    }
};

TEST(WirelessManagedAudio, SoundReachesAudiodAndEveryCreditReturnsOnce) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    auto audiod = s.attach();
    for (int i = 0; i < 100; ++i) {
        ASSERT_NO_FATAL_FAILURE(s.speak_all(1));
        audiod.read();
        audiod.present_all();
    }
    ASSERT_TRUE(s.until([&] { s.hear(); audiod.read(); return !s.outstanding && audiod.heard[1].size() == s.said.size(); }));
    EXPECT_EQ(audiod.heard[1], s.said);
    EXPECT_EQ(s.credited, 100U);
    EXPECT_EQ(audiod.streams.size(), 1U);

    // Guidance and system sound, 16 kHz mono, in their own roles.
    for (const std::uint8_t role : {std::uint8_t{2}, std::uint8_t{3}}) {
        const auto channel = static_cast<std::uint8_t>(99 + role);
        ASSERT_TRUE(s.tell(0, proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{channel}}).value()));
        ASSERT_TRUE(s.tell(channel, proto::encode(proto::AvSinkSetup{}).value()));
        ASSERT_TRUE(s.tell(channel, proto::encode(proto::AvSinkStart{role, 0}).value()));
        const std::vector<std::byte> voice(1024 * 2, std::byte{role});
        for (std::size_t i = 1; i <= 3; ++i) {
            ASSERT_TRUE(s.tell(channel, av_data_msg(9'000'000 + i * 64'000, voice)));
            ASSERT_TRUE(s.until([&] { s.hear(); audiod.read(); return s.acks[channel] == i &&
                                          audiod.heard[role].size() == i * voice.size(); }));
        }
        EXPECT_EQ(audiod.heard[role], std::vector<ipc::audio::Byte>(3 * voice.size(), role));
    }
    audiod.present_all();
    s.expect_responsive();

    // The link goes: END `session_ended`, then AA closes its side.
    s.phone->close();
    ASSERT_TRUE(s.until([&] { audiod.read(); return audiod.eof; }));
    EXPECT_EQ(audiod.streams.begin()->second.end, 3U);
    audiod.settle_all();
    audiod.close();
    ASSERT_EQ(s.f.join_runtime(), 0);
    EXPECT_FALSE(s.f.handoff->active());
    // As run_managed's loop does between phone sessions.
    std::jthread supervisor{[&](const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            s.f.handoff->poll();
            (void)s.f.bus->cycle(aa::core::Milliseconds{5});
        }
    }};
    ASSERT_TRUE(s.confirm("drained"));
    ASSERT_TRUE(s.until([&] { return s.resources().at("audio.state") == "granted"; }));
    const auto t = s.totals(s.grant);
    s.expect_balanced(t, 100 * ManagedSound::kFrames);
    EXPECT_EQ(s.number(t, "media.presented"), 100 * ManagedSound::kFrames);
    EXPECT_EQ(t.at("media.phone_loss"), "none");
    for (const std::string role : {"guidance", "system"}) {
        EXPECT_EQ(s.number(t, role + ".submitted"), 3 * 1024U);
        EXPECT_EQ(s.number(t, role + ".presented"), 3 * 1024U);
    }
}

TEST(WirelessManagedAudio, SoundWithoutAGrantIsAcknowledgedAndCounted) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.speak_all(40));
    ASSERT_TRUE(s.until([&] { s.hear(); return !s.outstanding; }));
    EXPECT_EQ(s.credited, 40U);
    EXPECT_EQ(s.number(s.resources(), "audio.ungranted.media"), 40 * ManagedSound::kFrames);
    s.expect_responsive();
}

TEST(WirelessManagedAudio, FocusIsTheControllersAndARevokeTellsThePhoneFirst) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    const auto ask = [&](std::uint8_t type) {
        ASSERT_TRUE(s.tell(0, {std::byte{0}, std::byte{18}, std::byte{8}, std::byte{type}}));
    };
    const auto told = [&](std::uint32_t state, bool unsolicited) {
        EXPECT_TRUE(s.until([&] { s.hear(); return !s.focus.empty(); }));
        const auto got = std::exchange(s.focus, {});
        ASSERT_EQ(got.size(), 1U);
        EXPECT_EQ(got[0].first, state);
        EXPECT_EQ(got[0].second, unsolicited);
    };
    // Without a grant AA answers, and never with a gain.
    ask(1);
    told(3, false);
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    ask(1);
    ipc::ControlBusClient::ContractSignal request;
    ASSERT_TRUE(s.until([&] {
        auto next = s.f.consumer_client->wait_signal(aa::core::Milliseconds{20});
        if (!next || next.value().member != "AudioFocusRequested" || !next.value().grant_number) return false;
        request = next.value();
        return true;
    }));
    s.hear();
    EXPECT_TRUE(s.focus.empty()) << "AA answered for the controller";
    ASSERT_TRUE(s.f.consumer_client->reply_audio_focus(
        ManagedSound::kCore, request.registration.value, s.session, s.grant, request.focus_request, 1));
    told(1, false);
    ASSERT_TRUE(s.f.consumer_client->set_audio_focus(ManagedSound::kCore, s.grant, s.session, 5));
    told(5, true);
    auto audiod = s.attach();
    ASSERT_TRUE(s.revoke());
    told(3, true);
    EXPECT_FALSE(s.f.consumer_client->set_audio_focus(ManagedSound::kCore, s.grant, s.session, 1));
    EXPECT_EQ(s.resources().at("audio.state"), "revoking");
    audiod.close();
    ASSERT_TRUE(s.confirm());
    EXPECT_TRUE(s.until([&] { return s.totals(s.grant).at("state") == "released"; }));
    s.expect_responsive();
}

TEST(WirelessManagedAudio, AStalledAudiodHoldsUpNobodyAndLosesNothing) {
    ManagedSound s;
    std::size_t pictures{};
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    auto audiod = s.attach();
    for (const auto stall : {300ms, 1200ms, 6000ms}) {
        SCOPED_TRACE(stall.count());
        const auto began = Clock::now();
        const auto before = s.deliveries;
        const auto shown = s.acks[99];
        while (Clock::now() - began < stall) {
            if (s.acks[99] == pictures) {
                ASSERT_TRUE(s.tell(99, av_data_msg(1'000'000 + ++pictures * 33'333, {std::byte{0}})));
            }
            // In real time: 2048 frames every 42.7 ms.
            if (Clock::now() - began > (s.deliveries - before) * 42'667us) (void)s.speak();
            ASSERT_NO_FATAL_FAILURE(s.expect_responsive());
        }
        // 2 s fit. What the phone still holds it sends later: no loss in AA.
        const auto t = s.totals(s.grant);
        EXPECT_EQ(t.at("media.phone_loss"), stall > 2s ? "possible" : "none");
        EXPECT_EQ(s.outstanding, stall > 2s ? ManagedSound::kWindow : s.outstanding);
        EXPECT_GT(s.acks[99] - shown, static_cast<std::size_t>(stall / 50ms)) << "video was held up";
        ASSERT_TRUE(s.until([&] {
            audiod.read();
            audiod.present_all();
            s.hear();
            return !s.outstanding && audiod.heard[1].size() == s.said.size();
        }));
    }
    EXPECT_EQ(audiod.heard[1], s.said);
    EXPECT_EQ(s.credited, s.deliveries);
    EXPECT_TRUE(s.until([&] { return s.number(s.totals(s.grant), "media.held") == 0; }));
}

TEST(WirelessManagedAudio, ADeadAudiodLeavesThePhoneSessionAloneUntilTheNextGrant) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    {
        auto audiod = s.attach();
        ASSERT_NO_FATAL_FAILURE(s.speak_all(10));
        ASSERT_TRUE(s.until([&] { audiod.read(); return audiod.heard[1].size() == s.said.size(); }));
    }
    ASSERT_TRUE(s.until([&] { return s.resources().at("audio.stream_state") == "eof"; }));
    while (s.credited < 46) { // 2000 ms of 2048 frames, the rest waits unpaid
        const auto had = s.credited;
        (void)s.speak();
        ASSERT_NO_FATAL_FAILURE(s.hear());
        if (s.credited == had && s.outstanding == ManagedSound::kWindow) break;
    }
    s.expect_responsive();
    const auto first = s.grant;
    ASSERT_NO_FATAL_FAILURE(s.take_grant(first));
    const auto second = std::exchange(s.grant, first);
    ASSERT_TRUE(s.confirm());
    s.grant = second;
    EXPECT_TRUE(s.until([&] { s.hear(); return !s.outstanding; })) << "a credit was lost";
    EXPECT_EQ(s.credited, s.deliveries);
    const auto t = s.totals(first);
    const auto ungranted = s.number(s.resources(), "audio.ungranted.media");
    s.expect_balanced(t, s.deliveries * ManagedSound::kFrames - ungranted);
    EXPECT_EQ(s.number(t, "media.unreported"), 10 * ManagedSound::kFrames);

    auto audiod = s.attach();
    const auto from = s.said.size();
    ASSERT_NO_FATAL_FAILURE(s.speak_all(10));
    ASSERT_TRUE(s.until([&] { audiod.read(); return audiod.heard[1].size() == s.said.size() - from; }));
    EXPECT_TRUE(std::equal(audiod.heard[1].begin(), audiod.heard[1].end(), s.said.begin() + static_cast<std::ptrdiff_t>(from)));
}

TEST(WirelessManagedAudio, ARestartedChannelIsNotPaidForTheOneBefore) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    // No endpoint. The sound waits until the capacity is full.
    for (int quiet = 0; quiet < 2;) {
        const auto had = s.credited;
        while (s.speak()) {}
        ASSERT_NO_FATAL_FAILURE(s.hear());
        quiet = s.credited == had ? quiet + 1 : 0;
    }
    ASSERT_EQ(s.outstanding, ManagedSound::kWindow);
    ASSERT_TRUE(s.tell(100, proto::encode(proto::AvSinkStop{}).value()));
    ASSERT_TRUE(s.tell(100, proto::encode(proto::AvSinkStart{++s.stream, 0}).value()));
    s.outstanding = s.credited = s.old_credits = 0;
    ASSERT_TRUE(s.speak());
    s.hear();
    EXPECT_EQ(s.credited, 0U);
    ASSERT_TRUE(s.revoke());
    EXPECT_TRUE(s.until([&] { s.hear(); return s.credited == 1; }));
    s.hear();
    EXPECT_EQ(s.credited, 1U);
    EXPECT_EQ(s.old_credits, 0U);
}

TEST(WirelessManagedAudio, ARestartedChannelIsANewStream) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    auto audiod = s.attach();
    const auto all_heard = [&] {
        return s.until([&] { s.hear(); audiod.read(); return !s.outstanding && audiod.heard[1].size() == s.said.size(); });
    };
    ASSERT_NO_FATAL_FAILURE(s.speak_all(5));
    ASSERT_TRUE(all_heard());
    ASSERT_TRUE(s.tell(100, proto::encode(proto::AvSinkStop{}).value()));
    ASSERT_TRUE(s.tell(100, proto::encode(proto::AvSinkStart{++s.stream, 0}).value()));
    ASSERT_NO_FATAL_FAILURE(s.speak_all(3));
    ASSERT_TRUE(all_heard());
    EXPECT_EQ(audiod.heard[1], s.said);
    ASSERT_EQ(audiod.streams.size(), 2U);
    const auto& first = audiod.streams.begin()->second;
    const auto& second = audiod.streams.rbegin()->second;
    EXPECT_EQ(first.end, 1U);
    EXPECT_EQ(first.frames, 5 * ManagedSound::kFrames);
    EXPECT_EQ(second.end, 0U);
    EXPECT_EQ(second.frames, 3 * ManagedSound::kFrames);
    audiod.present_all();
    ASSERT_TRUE(s.until([&] { return s.number(s.totals(s.grant), "media.held") == 0; }));
    const auto t = s.totals(s.grant);
    s.expect_balanced(t, 8 * ManagedSound::kFrames);
    EXPECT_EQ(s.number(t, "media.presented"), 8 * ManagedSound::kFrames);
}

TEST(WirelessManagedAudio, AnUnattachedGrantIsRevokedOnlyOnceThePhoneWasTold) {
    ManagedSound s;
    std::atomic<int> revoke{0}; // 1 asks for it, 2 when done
    ipc::ResourceState unwritten{};
    // Just before the receiver writes to the phone: the old grant's gain still
    // waits there when the revoke comes.
    s.before_service = [&](app::WiredSession&, bool) {
        if (revoke != 1) return;
        auto& service = s.f.bus->service();
        auto& grants = *service.resource_grants();
        auto& control = s.f.audio_control;
        EXPECT_TRUE(control.set_focus(ManagedSound::kCore, s.grant, s.session, 1));
        control.poll(Clock::now());
        EXPECT_TRUE(grants.revoke_resource(service.registered_consumer(), ManagedSound::kCore, "audio", s.grant, 5000,
                                           "other_app", Clock::now()));
        for (int i = 0; i < 3; ++i) control.poll(Clock::now());
        unwritten = grants.state_of(ipc::ResourceKind::audio);
        revoke = 2;
    };
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    revoke = 1;
    ASSERT_TRUE(s.until([&] { s.hear(); return revoke == 2 && !s.focus.empty(); }));
    EXPECT_EQ(unwritten, ipc::ResourceState::revoking) << "released before the phone was told";
    EXPECT_TRUE(s.until([&] { return s.totals(s.grant).at("state") == "released"; }));
    s.hear();
    EXPECT_EQ(s.focus.back(), (std::pair<std::uint32_t, bool>{3, true}));
}

TEST(WirelessManagedAudio, AnOversizeDeliveryEndsThePhoneSession) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    auto audiod = s.attach();
    ASSERT_TRUE(s.speak(4801));
    ASSERT_TRUE(s.until([&] { audiod.read(); return audiod.eof; }));
    EXPECT_EQ(s.f.join_runtime(), 0);
    EXPECT_FALSE(s.f.handoff->active());
}

TEST(WirelessManagedAudio, ADeadControllerEndsTheSessionAndTheEndpoint) {
    ManagedSound s;
    ASSERT_NO_FATAL_FAILURE(s.start());
    ASSERT_NO_FATAL_FAILURE(s.take_grant());
    auto audiod = s.attach();
    ASSERT_NO_FATAL_FAILURE(s.speak_all(10));
    ASSERT_TRUE(s.until([&] { audiod.read(); return audiod.heard[1].size() == s.said.size(); }));
    s.f.consumer_client.reset();
    ASSERT_TRUE(s.until([&] { audiod.read(); return audiod.eof; }));
    EXPECT_EQ(audiod.streams.begin()->second.end, 3U);
    EXPECT_EQ(s.f.join_runtime(), 0);
}

// The phone never comes: the attempt ends at its limit, and the grant stays for the next StartSession.
TEST(WirelessAudioRuntime, ManagedAttemptThatExpiresKeepsItsWifiGrant) {
    RuntimeFixture f;
    f.managed_selection = true;
    f.attempt_limit = 1s;
    f.phone_absent = true;
    f.keep_running = [](auto, const auto&) { return true; };
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_GT(f.initial_wifi_grant, 0U);

    const auto until = Clock::now() + 5s;
    while (f.runtime_exit.load() < 0 && Clock::now() < until) std::this_thread::sleep_for(20ms);
    ASSERT_EQ(f.runtime_exit.load(), 0);
    EXPECT_EQ(f.backend->reconnect_calls(), 1U);
    ASSERT_EQ(f.join_runtime(), 0);
    auto* grants = f.bus->service().resource_grants();
    ASSERT_TRUE(grants);
    EXPECT_FALSE(grants->barrier_raised());
    // As the supervisor does between runs: once the hotspot is proven gone, the same grant is good again.
    const auto owner = f.bus->service().registered_consumer();
    const auto settled = Clock::now() + 5s;
    while (!grants->permits_session(ipc::ResourceKind::wifi, owner) && Clock::now() < settled) {
        f.managed_wifi->poll(*grants);
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_TRUE(grants->permits_session(ipc::ResourceKind::wifi, owner));
    EXPECT_EQ(static_cast<int>(grants->state_of(ipc::ResourceKind::wifi)),
              static_cast<int>(ipc::ResourceState::granted));
}

// #186, #483: over Wi-Fi the phone is offered 1080p60 first when the display
// has reported the path it uses usable, and the baseline alone when it has not.
TEST(WirelessAudioRuntime, AutomaticOffers1080p60FirstForAReportedHardwarePath) {
    for (const auto& [saved, reported, cause] : {std::tuple{"automatic", "gpu_zero_copy", ""},
                                                 std::tuple{"automatic", "gpu_zero_copy", "not_built"},
                                                 std::tuple{"nvdec_cpu", "nvdec_cpu", ""}}) {
        RuntimeFixture f;
        f.video_settings.emplace(f.dir.path / "video-settings", aa::config::default_video_profiles(), false);
        ASSERT_TRUE(f.video_settings->set_path(saved));
        ASSERT_TRUE(f.video_settings->report_support(reported, cause));
        ASSERT_NO_FATAL_FAILURE(f.start());
        ASSERT_TRUE(f.backend->wait_authorized(1));
        auto phone = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone);
        ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
        auto expected = aa::config::default_video_profiles();
        if (*cause == '\0') expected.insert(expected.begin(), aa::config::kZeroCopyVideoProfile);
        EXPECT_EQ(phone.value()->offered_video, expected) << reported << cause;
        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone.value()->close();
        EXPECT_EQ(f.stop_and_join(), 0);
    }
}

TEST(WirelessAudioRuntime, VideoSelectionClearsBetweenWirelessSessions) {
    RuntimeFixture f;
    f.video_settings.emplace(f.dir.path / "video-settings", aa::config::default_video_profiles(), false);
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));

    auto first = PhonePeer::connect(f.port);
    ASSERT_TRUE(first);
    ASSERT_NO_FATAL_FAILURE(first.value()->handshake_and_open_av());
    const auto selected = f.consumer_client->get_video_settings();
    ASSERT_TRUE(selected);
    ASSERT_EQ(selected.value().at("profile.status"), "selected");
    ASSERT_EQ(selected.value().at("effective.profile"), "1280x720@30:h264");
    const auto accepted = f.consumer_client->list_video_options();
    ASSERT_TRUE(accepted);
    EXPECT_TRUE(std::ranges::any_of(accepted.value(), [](const auto& row) {
        const auto phone = row.find("phone");
        return phone != row.end() && phone->second == "accepted";
    }));

    first.value()->close();
    ASSERT_TRUE(f.backend->wait_authorized(2));
    const auto retrying = f.consumer_client->get_video_settings();
    ASSERT_TRUE(retrying);
    EXPECT_EQ(retrying.value().at("profile.status"), "idle");
    EXPECT_TRUE(retrying.value().at("effective.profile").empty());
    const auto options = f.consumer_client->list_video_options();
    ASSERT_TRUE(options);
    for (const auto& row : options.value()) {
        if (const auto phone = row.find("phone"); phone != row.end()) {
            EXPECT_EQ(phone->second, "unknown");
        }
    }

    auto second = PhonePeer::connect(f.port);
    ASSERT_TRUE(second);
    ASSERT_NO_FATAL_FAILURE(second.value()->handshake_and_open_av(-7, false));
    const auto waiting = f.consumer_client->get_video_settings();
    ASSERT_TRUE(waiting);
    EXPECT_EQ(waiting.value().at("profile.status"), "awaiting_phone");
    EXPECT_TRUE(waiting.value().at("effective.profile").empty());
    EXPECT_TRUE(f.consumer_client->stop_projection());
    second.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

// #204: RequestIdrRecovery answers OK only when a recovery would be
// dispatched. The bus is built with projection mode's gate from main.cpp:
// refused with no session, accepted while video projects, refused again once
// the session is `degraded` (WiredSession::request_video_idr() refuses it
// too), and accepted while the wired worker runs.
TEST(WirelessAudioRuntime, ScreenChoiceReachesThePhoneWithoutInterruptingAudio) {
    RuntimeFixture f;
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    ASSERT_TRUE(f.consumer_client->set_screen_visible(false));
    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    auto consumer = ipc::connect_video_consumer({(f.dir.path / "v.sock").string()}, {{}, ipc::current_uid()});
    ASSERT_TRUE(consumer);
    const auto expect_focus = [&](proto::VideoFocusMode mode, bool unsolicited) {
        auto message = phone.value()->recv_msg(3s);
        ASSERT_TRUE(message);
        EXPECT_EQ(message.value().channel, 99);
        EXPECT_EQ(message.value().payload, proto::encode(proto::VideoFocusNotification{mode, unsolicited}).value());
    };
    for (unsigned cycle = 0; cycle < 10; ++cycle) {
        SCOPED_TRACE(cycle);
        ASSERT_TRUE(phone.value()->send_msg(99, proto::encode(
            proto::VideoFocusRequest{proto::VideoFocusMode::projected}).value()));
        ASSERT_NO_FATAL_FAILURE(expect_focus(proto::VideoFocusMode::native, false));
        ASSERT_TRUE(phone.value()->send_msg(100, av_data_msg(1'000'000'000ULL + cycle * 50'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(phone.value()->wait_audio_ack(-7));
        ASSERT_TRUE(f.consumer_client->set_screen_visible(true));
        ASSERT_NO_FATAL_FAILURE(expect_focus(proto::VideoFocusMode::projected, true));
        ASSERT_TRUE(f.consumer_client->set_screen_visible(false));
        ASSERT_NO_FATAL_FAILURE(expect_focus(proto::VideoFocusMode::native, true));
    }
    EXPECT_TRUE(f.consumer_client->stop_projection());
    phone.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

TEST(WirelessAudioRuntime, ManagedMidCheckpointVideoEofRetiresInputAndKeepsSessionAndAudio) {
    RuntimeFixture f;
    f.managed_selection = true;
    f.use_managed_video = true;
    f.keep_running = [](auto, const auto&) { return true; };

    std::atomic<bool> trigger_mid_eof{false};
    std::atomic<bool> mid_eof_fired{false};
    std::optional<ipc::VideoConsumer> ui1_video;
    ipc::InputSender ui1_input;
    f.on_mid_checkpoint = [&] {
        if (!trigger_mid_eof.exchange(false)) return;
        // Close UI 1's video socket BETWEEN the early and late managed polls of
        // a single checkpoint(), while leaving UI 1's input socket open and
        // pushing a key event onto it immediately.
        if (ui1_video) ui1_video->close();
        const int fd = ui1_input.native_handle();
        if (fd >= 0) {
            std::array<std::uint8_t, ipc::kInputRecordBytes> rec{};
            ipc::encode_input_record(rec, ipc::KeyEvent{66, false});
            (void)::send(fd, rec.data(), rec.size(), MSG_NOSIGNAL);
        }
        mid_eof_fired.store(true);
    };
    std::atomic<bool> arm_pre_open_reconnect{false};
    std::atomic<bool> pre_open_reconnect_fired{false};
    f.on_before_screen_gate_open = [&] {
        if (!arm_pre_open_reconnect.exchange(false)) return;
        // Synchronized interleaving: stale UI 1's real InputSender (still bound
        // to its own open token) reconnects and sends key events RIGHT BEFORE the
        // gate opens for attachment 2.
        (void)ui1_input.send(ipc::KeyEvent{66, false});
        (void)ui1_input.send(ipc::KeyEvent{66, true});
        pre_open_reconnect_fired.store(true);
    };

    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    const auto screen_grant = f.consumer_client->grant_resource(42, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());

    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    ASSERT_NO_FATAL_FAILURE(f.await_active(*phone.value()));
    // Open input channel (104) so input events cross the wire.
    ASSERT_TRUE(phone.value()->send_msg(0, proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{104}}).value()));
    ASSERT_TRUE(phone.value()->recv_msg(3s));

    // UI 1 connects video + input; gate opens (phone receives projected focus) and UI 1 input works.
    const auto vsock = ipc::VideoSocketPath{(f.dir.path / "v.sock").string()};
    const auto isock = ipc::InputSocketPath{(f.dir.path / "i.sock").string()};
    auto c1 = ipc::connect_video_consumer(vsock, {{}, ipc::current_uid(), aa::core::Milliseconds{2000}});
    ASSERT_TRUE(c1.has_value());
    ui1_video.emplace(std::move(c1.value()));

    const auto wait_focus = [&](proto::VideoFocusMode expected) {
        const auto until = Clock::now() + 3s;
        while (Clock::now() < until) {
            auto msg = phone.value()->recv_msg(500ms);
            if (!msg) continue;
            if (msg.value().channel == 99 &&
                msg.value().payload == proto::encode(proto::VideoFocusNotification{expected, true}).value()) {
                return true;
            }
        }
        return false;
    };
    ASSERT_TRUE(wait_focus(proto::VideoFocusMode::projected));

    const auto open_token = [&] {
        return std::stoull(f.consumer_client->get_resources().value().at("screen.open_token"));
    };
    ui1_input.attach(isock, ipc::current_uid(), open_token());
    ASSERT_TRUE(ui1_input.send(ipc::KeyEvent{66, true}).has_value());
    bool got_ui1_input = false;
    for (int i = 0; i < 20 && !got_ui1_input; ++i) {
        (void)phone.value()->send_msg(0, proto::encode(proto::PingRequest{10 + static_cast<std::int64_t>(i), false, {}}).value());
        auto msg = phone.value()->recv_msg(250ms);
        if (msg && msg.value().channel == 104) got_ui1_input = true;
    }
    ASSERT_TRUE(got_ui1_input);

    // Trigger video EOF + old-socket input write mid-checkpoint.
    trigger_mid_eof.store(true);
    const auto eof_until = Clock::now() + 3s;
    while (!mid_eof_fired.load() && Clock::now() < eof_until) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(mid_eof_fired.load());

    // Wake Runtime::run()'s poll loop so any leaked queued_input would be sent on channel 104
    // before the PingResponse(99) returns.
    ASSERT_TRUE(phone.value()->send_msg(0, proto::encode(proto::PingRequest{99, false, {}}).value()));
    // Gate must close in the same turn (native focus sent). The phone got UI 1's key 66 press, so
    // its release, and nothing else, goes out on channel 104 before native focus (#521).
    bool saw_native = false;
    bool saw_ping99 = false;
    unsigned input_messages = 0;
    bool input_after_native = false;
    const auto drain_until = Clock::now() + 3s;
    while ((!saw_native || !saw_ping99) && Clock::now() < drain_until) {
        auto msg = phone.value()->recv_msg(3s);
        ASSERT_TRUE(msg);
        if (msg.value().channel == 104) {
            ++input_messages;
            input_after_native = input_after_native || saw_native;
            // Everything after the message id and timestamp is the key itself.
            const auto up = proto::encode_input_report(aa::input::NormalizedKey{66, false}, 0);
            ASSERT_TRUE(up);
            const auto key = std::span{up.value()}.subspan(4);
            const auto got = std::span{msg.value().payload};
            ASSERT_GT(got.size(), key.size());
            EXPECT_TRUE(std::ranges::equal(got.last(key.size()), key));
        }
        if (msg.value().channel == 0 &&
            msg.value().payload == proto::encode(proto::PingResponse{99, {}}).value()) {
            saw_ping99 = true;
        }
        if (msg.value().channel == 99 &&
            msg.value().payload == proto::encode(proto::VideoFocusNotification{proto::VideoFocusMode::native, true}).value()) {
            saw_native = true;
        }
    }
    EXPECT_TRUE(saw_native);
    EXPECT_TRUE(saw_ping99);
    EXPECT_EQ(input_messages, 1u);
    EXPECT_FALSE(input_after_native);

    // Same AAP session and audio continue uninterrupted.
    ASSERT_TRUE(phone.value()->send_msg(100, av_data_msg(2'000'000'000ULL, pcm_50ms())));
    ASSERT_TRUE(phone.value()->wait_audio_ack(-7));
    const auto res = f.consumer_client->get_resources();
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.retiring_attachment"), "1");
    EXPECT_EQ(res.value().at("screen.gate"), "closed");

    // Arm synchronized pre-open reconnect from stale UI 1 right before UI 2's
    // gate opens. None of UI 1's reconnected records may survive into the
    // reopened gate.
    arm_pre_open_reconnect.store(true);

    // Confirm UI 1 retired, attach UI 2 (video): gate reopens with ZERO old
    // input events forwarded on channel 104 before UI 2 sends its own input.
    ASSERT_TRUE(f.consumer_client->confirm_screen_retired(42, screen_grant.value(), 1).has_value());
    auto ui2_video = ipc::connect_video_consumer(vsock, {{}, ipc::current_uid(), aa::core::Milliseconds{2000}});
    ASSERT_TRUE(ui2_video.has_value());
    ASSERT_TRUE(wait_focus(proto::VideoFocusMode::projected));
    EXPECT_TRUE(pre_open_reconnect_fired.load());
    ASSERT_TRUE(phone.value()->send_msg(0, proto::encode(proto::PingRequest{150, false, {}}).value()));
    bool saw_ping150 = false;
    bool saw_stale_reopen_input = false;
    const auto reopen_until = Clock::now() + 3s;
    while (!saw_ping150 && Clock::now() < reopen_until) {
        auto msg = phone.value()->recv_msg(3s);
        ASSERT_TRUE(msg);
        if (msg.value().channel == 104) saw_stale_reopen_input = true;
        if (msg.value().channel == 0 &&
            msg.value().payload == proto::encode(proto::PingResponse{150, {}}).value()) {
            saw_ping150 = true;
        }
    }
    EXPECT_TRUE(saw_ping150);
    EXPECT_FALSE(saw_stale_reopen_input);

    ipc::InputSender ui2_input;
    ui2_input.attach(isock, ipc::current_uid(), open_token());
    ASSERT_TRUE(ui2_input.send(ipc::KeyEvent{66, true}).has_value());
    bool got_ui2_input = false;
    for (int i = 0; i < 20 && !got_ui2_input; ++i) {
        (void)phone.value()->send_msg(0, proto::encode(proto::PingRequest{200 + static_cast<std::int64_t>(i), false, {}}).value());
        auto msg = phone.value()->recv_msg(250ms);
        if (msg && msg.value().channel == 104) got_ui2_input = true;
    }
    EXPECT_TRUE(got_ui2_input);

    EXPECT_TRUE(f.consumer_client->start_session(42, "wireless", {}));
    phone.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

// One phone session plus the infotainment side of a managed wireless run.
struct ManagedUiRun final {
    RuntimeFixture f;
    std::unique_ptr<PhonePeer> phone;
    std::uint64_t grant{0};
    unsigned inputs{0}; // input reports the phone has received so far
    std::int64_t ping{1000};

    explicit ManagedUiRun(std::filesystem::path socket_dir = {}) {
        f.managed_selection = true;
        f.use_managed_video = true;
        f.socket_dir = std::move(socket_dir);
        f.keep_running = [](auto, const auto&) { return true; };
    }
    void start() {
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 40s));
        ASSERT_TRUE(f.backend->wait_authorized(1));
        const auto screen = f.consumer_client->grant_resource(42, "screen", 0, 0, {});
        ASSERT_TRUE(screen.has_value());
        grant = screen.value();
        auto peer = PhonePeer::connect(f.port);
        ASSERT_TRUE(peer);
        phone = std::move(peer).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av());
        ASSERT_NO_FATAL_FAILURE(f.await_active(*phone));
        ASSERT_TRUE(phone->send_msg(0, proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{104}}).value()));
        ASSERT_TRUE(phone->recv_msg(3s));
    }
    void stop() {
        EXPECT_TRUE(f.consumer_client->start_session(42, "wireless", {}));
        phone->close();
        EXPECT_EQ(f.stop_and_join(), 0);
    }
    [[nodiscard]] aa::core::Result<ipc::VideoConsumer> connect_video() const {
        return ipc::connect_video_consumer({(f.sockets() / "v.sock").string()},
                                           {{}, ipc::current_uid(), aa::core::Milliseconds{2000}});
    }
    void bind(ipc::InputSender& sender, std::uint64_t token) const {
        sender.attach({(f.sockets() / "i.sock").string()}, ipc::current_uid(), token);
    }
    [[nodiscard]] std::string resource(const std::string& key) {
        return f.consumer_client->get_resources().value().at(key);
    }
    [[nodiscard]] std::uint64_t token() { return std::stoull(resource("screen.open_token")); }

    // Read phone messages until `done`, counting every input report on the way.
    template <class Predicate> [[nodiscard]] bool read_until(Predicate done) {
        const auto until = Clock::now() + 3s;
        while (Clock::now() < until) {
            auto message = phone->recv_msg(500ms);
            if (!message) continue;
            if (message.value().channel == 104) ++inputs;
            if (done(message.value())) return true;
        }
        return false;
    }
    [[nodiscard]] bool focus(proto::VideoFocusMode mode) {
        const auto wanted = proto::encode(proto::VideoFocusNotification{mode, true}).value();
        return read_until([&](const auto& m) { return m.channel == 99 && m.payload == wanted; });
    }
    // Everything the receiver forwarded before answering this ping is counted.
    [[nodiscard]] bool fence() {
        const auto id = ++ping;
        if (!phone->send_msg(0, proto::encode(proto::PingRequest{id, false, {}}).value())) return false;
        const auto wanted = proto::encode(proto::PingResponse{id, {}}).value();
        return read_until([&](const auto& m) { return m.channel == 0 && m.payload == wanted; });
    }
    // Nothing queued so far is forwarded, and then `sender`'s event is. The
    // receiver serves one connection at a time, so a wrongly admitted earlier one
    // would otherwise pass for `sender`: give it several turns to show up first.
    void expect_only_forwarded(ipc::InputSender& sender) {
        const auto before = inputs;
        for (int i = 0; i < 5; ++i) ASSERT_TRUE(fence());
        ASSERT_EQ(inputs, before);
        // The listener holds two pending connections; retry while stale ones drain.
        bool sent = false;
        for (int i = 0; i < 100 && !(sent = sender.send(ipc::KeyEvent{66, true}).has_value()); ++i) {
            ASSERT_TRUE(fence());
        }
        ASSERT_TRUE(sent);
        for (int i = 0; i < 100 && inputs == before; ++i) ASSERT_TRUE(fence());
        ASSERT_TRUE(fence());
        EXPECT_EQ(inputs, before + 1);
    }
};

TEST(WirelessAudioRuntime, ManagedLogsOnlyTouchesForwardedWhileVisible) {
    StdoutCapture capture;
    ManagedUiRun run;
    ASSERT_NO_FATAL_FAILURE(run.start());
    auto video = run.connect_video();
    ASSERT_TRUE(video.has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));
    const auto token = run.token();
    const auto tap = [&](ipc::InputSender& sender) {
        run.bind(sender, token);
        ASSERT_TRUE(sender.send(ipc::TouchEvent{200, 200, ipc::TouchAction::down}).has_value());
        ASSERT_TRUE(sender.send(ipc::TouchEvent{200, 200, ipc::TouchAction::up}).has_value());
    };
    ipc::InputSender visible;
    ASSERT_NO_FATAL_FAILURE(tap(visible));
    for (int i = 0; i < 100 && run.inputs < 2; ++i) ASSERT_TRUE(run.fence());
    ASSERT_EQ(run.inputs, 2U);

    ASSERT_TRUE(run.f.consumer_client->set_screen_visible(false).has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::native));
    ASSERT_EQ(run.resource("screen.gate"), "closed");
    ipc::InputSender hidden;
    ASSERT_NO_FATAL_FAILURE(tap(hidden));
    for (int i = 0; i < 5; ++i) ASSERT_TRUE(run.fence());
    EXPECT_EQ(run.inputs, 2U);
    run.stop();

    std::istringstream lines(capture.stop());
    unsigned forwarded = 0;
    for (std::string line; std::getline(lines, line);) {
        if (!line.starts_with(R"({"event":"input_forwarded",)")) continue;
        constexpr std::string_view prefix = R"({"event":"input_forwarded","ok":"true","emit_ns":)";
        ASSERT_TRUE(line.starts_with(prefix));
        EXPECT_EQ(line.find_first_not_of("0123456789", prefix.size()), line.size() - 1);
        EXPECT_EQ(line.back(), '}');
        ++forwarded;
    }
    EXPECT_EQ(forwarded, 2U);
}

TEST(WirelessAudioRuntime, ManagedHideShowNeedsTheNewTokenAndNeverLogsIt) {
    StdoutCapture capture;
    std::uint64_t token1 = 0;
    std::uint64_t token2 = 0;
    {
        ManagedUiRun run;
        ipc::InputSender input;
        std::atomic<bool> armed{false};
        std::atomic<bool> fired{false};
        run.f.on_before_screen_gate_open = [&] {
            if (!armed.exchange(false)) return;
            (void)input.send(ipc::KeyEvent{66, false}); // a retired descriptor may swallow one
            EXPECT_TRUE(input.send(ipc::KeyEvent{66, true}).has_value());
            fired.store(true);
        };
        ASSERT_NO_FATAL_FAILURE(run.start());
        EXPECT_EQ(run.token(), 0ULL);
        auto video = run.connect_video();
        ASSERT_TRUE(video.has_value());
        ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));
        token1 = run.token();
        ASSERT_NE(token1, 0ULL);
        run.bind(input, token1);
        ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(input));

        ASSERT_TRUE(run.f.consumer_client->set_screen_visible(false).has_value());
        ASSERT_TRUE(run.focus(proto::VideoFocusMode::native));
        EXPECT_EQ(run.resource("screen.gate"), "closed");
        EXPECT_EQ(run.resource("screen.retiring_attachment"), "0");
        EXPECT_EQ(run.token(), 0ULL);

        const auto before = run.inputs;
        armed.store(true);
        ASSERT_TRUE(run.f.consumer_client->set_screen_visible(true).has_value());
        ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));
        ASSERT_TRUE(fired.load());
        token2 = run.token();
        EXPECT_NE(token2, 0ULL);
        EXPECT_NE(token2, token1);
        EXPECT_EQ(run.resource("screen.attachment"), "1");
        ipc::InputSender fresh;
        run.bind(fresh, token2);
        ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(fresh));
        EXPECT_EQ(run.inputs, before + 1);
        run.stop();
    }
    const auto output = capture.stop();
    EXPECT_NE(output.find("\"event\":\"screen_gate\""), std::string::npos);
    EXPECT_EQ(output.find(std::to_string(token1)), std::string::npos);
    EXPECT_EQ(output.find(std::to_string(token2)), std::string::npos);
}

TEST(WirelessAudioRuntime, ManagedWaitingReplacementCannotBindBeforeItsGateOpens) {
    ManagedUiRun run;
    ASSERT_NO_FATAL_FAILURE(run.start());
    auto a = run.connect_video();
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));
    const auto a_token = run.token();
    ipc::InputSender a_input;
    run.bind(a_input, a_token);
    ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(a_input));

    // B completes its AAL1 handshake while A is alive, and waits for A's retirement.
    auto b = run.connect_video();
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::native));
    EXPECT_EQ(run.resource("screen.retiring_attachment"), "1");
    EXPECT_EQ(run.resource("screen.gate"), "closed");
    EXPECT_EQ(run.token(), 0ULL);

    // All B can know now is its attachment number and A's token. Both binds are
    // queued (they fill the listener's backlog) before the gate opens.
    const auto before = run.inputs;
    ipc::InputSender guessed;
    ipc::InputSender borrowed;
    run.bind(guessed, 2);
    run.bind(borrowed, a_token);
    ASSERT_TRUE(guessed.send(ipc::KeyEvent{66, true}).has_value());
    ASSERT_TRUE(borrowed.send(ipc::KeyEvent{66, true}).has_value());
    ASSERT_TRUE(run.f.consumer_client->confirm_screen_retired(42, run.grant, 1).has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));
    EXPECT_EQ(run.resource("screen.attachment"), "2");

    ipc::InputSender b_input;
    run.bind(b_input, run.token());
    ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(b_input));
    EXPECT_EQ(run.inputs, before + 1);
    run.stop();
}

TEST(WirelessAudioRuntime, ManagedSenderKeptAcrossReceiverRestartNeedsTheNewToken) {
    TempDir sockets;
    ipc::InputSender kept;
    std::uint64_t old_token = 0;
    {
        ManagedUiRun first{sockets.path};
        ASSERT_NO_FATAL_FAILURE(first.start());
        auto video = first.connect_video();
        ASSERT_TRUE(video.has_value());
        ASSERT_TRUE(first.focus(proto::VideoFocusMode::projected));
        old_token = first.token();
        first.bind(kept, old_token);
        ASSERT_NO_FATAL_FAILURE(first.expect_only_forwarded(kept));
        first.stop();
    }
    ManagedUiRun second{sockets.path};
    ASSERT_NO_FATAL_FAILURE(second.start());
    auto video = second.connect_video();
    ASSERT_TRUE(video.has_value());
    ASSERT_TRUE(second.focus(proto::VideoFocusMode::projected));
    EXPECT_EQ(second.resource("screen.attachment"), "1");
    const auto new_token = second.token();
    EXPECT_NE(new_token, old_token);
    // The kept sender reconnects by itself and re-binds its cached token.
    ASSERT_TRUE(kept.send(ipc::KeyEvent{66, true}).has_value());
    ipc::InputSender fresh;
    second.bind(fresh, new_token);
    ASSERT_NO_FATAL_FAILURE(second.expect_only_forwarded(fresh));
    EXPECT_EQ(second.inputs, 1U);
    second.stop();
}

struct RawInputClient final {
    int fd{-1};
    ~RawInputClient() {
        if (fd >= 0) ::close(fd);
    }
    RawInputClient() = default;
    RawInputClient(const RawInputClient&) = delete;
    RawInputClient& operator=(const RawInputClient&) = delete;
    RawInputClient(RawInputClient&& other) noexcept : fd(std::exchange(other.fd, -1)) {}
    RawInputClient& operator=(RawInputClient&& other) noexcept {
        if (this != &other) {
            if (fd >= 0) ::close(fd);
            fd = std::exchange(other.fd, -1);
        }
        return *this;
    }

    static RawInputClient connect(const std::filesystem::path& path) {
        RawInputClient client;
        client.fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (client.fd < 0) return client;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (::connect(client.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(client.fd);
            client.fd = -1;
        }
        return client;
    }
    [[nodiscard]] bool send_bytes(const void* data, std::size_t size) const {
        return fd >= 0 && ::send(fd, data, size, MSG_NOSIGNAL) == static_cast<ssize_t>(size);
    }
    [[nodiscard]] bool send_bind(std::uint64_t token) const {
        std::array<std::uint8_t, ipc::kInputRecordBytes> record{};
        ipc::encode_input_bind_record(record, token);
        return send_bytes(record.data(), record.size());
    }
    [[nodiscard]] bool send_key(std::int32_t keycode, bool pressed = true) const {
        std::array<std::uint8_t, ipc::kInputRecordBytes> record{};
        ipc::encode_input_record(record, ipc::KeyEvent{keycode, pressed});
        return send_bytes(record.data(), record.size());
    }
    [[nodiscard]] bool wait_closed(int timeout_ms = 1000) const {
        if (fd < 0) return false;
        pollfd pfd{fd, POLLIN | POLLRDHUP, 0};
        const int ready = ::poll(&pfd, 1, timeout_ms);
        if (ready <= 0) return false;
        if ((pfd.revents & (POLLHUP | POLLRDHUP | POLLERR)) != 0) return true;
        std::uint8_t byte{};
        const ssize_t n = ::recv(fd, &byte, sizeof(byte), MSG_DONTWAIT);
        return n == 0 || (n < 0 && errno == ECONNRESET);
    }
};

TEST(WirelessAudioRuntime, ManagedIdleBindExpiresWithoutForwarding) {
    std::atomic<std::int64_t> bind_now_ms{1000};
    std::atomic<int> clock_calls{0};
    ManagedUiRun run;
    run.f.input_bind_clock = [&] {
        clock_calls.fetch_add(1);
        return Clock::time_point{std::chrono::milliseconds{bind_now_ms.load()}};
    };
    ASSERT_NO_FATAL_FAILURE(run.start());
    auto video = run.connect_video();
    ASSERT_TRUE(video.has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));

    auto idle = RawInputClient::connect(run.f.sockets() / "i.sock");
    ASSERT_GE(idle.fd, 0);
    for (int i = 0; i < 50 && clock_calls.load() == 0; ++i) ASSERT_TRUE(run.fence());
    ASSERT_GT(clock_calls.load(), 0);
    EXPECT_FALSE(idle.wait_closed(0));

    bind_now_ms.fetch_add(aa::tools::kInputBindTimeout.count());
    ASSERT_TRUE(run.fence());
    EXPECT_TRUE(idle.wait_closed());
    EXPECT_EQ(run.inputs, 0U);

    ipc::InputSender fresh;
    run.bind(fresh, run.token());
    ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(fresh));
    EXPECT_EQ(run.inputs, 1U);
    run.stop();
}

TEST(WirelessAudioRuntime, ManagedLateValidBindAfterDeadlineIsRejected) {
    constexpr std::int64_t kT0Ms = 1000;
    const auto kTimeoutMs = aa::tools::kInputBindTimeout.count();
    std::atomic<int> phase{0};
    std::atomic<int> accept_calls{0};
    std::atomic<int> late_clock_step{0};
    std::atomic<bool> arm_late_bind{false};
    std::atomic<std::uint64_t> armed_token{0};
    RawInputClient late;

    ManagedUiRun run;
    run.f.input_bind_clock = [&] {
        if (phase.load() == 0) {
            accept_calls.fetch_add(1);
            return Clock::time_point{std::chrono::milliseconds{kT0Ms}};
        }
        const int step = late_clock_step.fetch_add(1);
        // Step 0 is the pre-receive check (1 ms left); step 1 is the post-receive check (expired).
        const auto offset = step == 0 ? (kTimeoutMs - 1) : kTimeoutMs;
        return Clock::time_point{std::chrono::milliseconds{kT0Ms + offset}};
    };
    run.f.on_mid_checkpoint = [&] {
        if (!arm_late_bind.exchange(false)) return;
        EXPECT_TRUE(late.send_bind(armed_token.load()));
        EXPECT_TRUE(late.send_key(68, true));
        phase.store(1);
    };
    ASSERT_NO_FATAL_FAILURE(run.start());
    auto video = run.connect_video();
    ASSERT_TRUE(video.has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));

    late = RawInputClient::connect(run.f.sockets() / "i.sock");
    ASSERT_GE(late.fd, 0);
    for (int i = 0; i < 50 && accept_calls.load() == 0; ++i) ASSERT_TRUE(run.fence());
    ASSERT_GT(accept_calls.load(), 0);

    armed_token.store(run.token());
    arm_late_bind.store(true);
    for (int i = 0; i < 50 && late_clock_step.load() < 2; ++i) ASSERT_TRUE(run.fence());
    ASSERT_GE(late_clock_step.load(), 2);
    EXPECT_TRUE(late.wait_closed());
    EXPECT_EQ(run.inputs, 0U);

    ipc::InputSender fresh;
    run.bind(fresh, run.token());
    ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(fresh));
    EXPECT_EQ(run.inputs, 1U);
    run.stop();
}

TEST(WirelessAudioRuntime, ManagedMalformedFirstRecordClosesWithoutForwarding) {
    ManagedUiRun run;
    ASSERT_NO_FATAL_FAILURE(run.start());
    auto video = run.connect_video();
    ASSERT_TRUE(video.has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));

    auto malformed = RawInputClient::connect(run.f.sockets() / "i.sock");
    ASSERT_GE(malformed.fd, 0);
    const std::array<std::uint8_t, 4> garbage{0xDE, 0xAD, 0xBE, 0xEF};
    ASSERT_TRUE(malformed.send_bytes(garbage.data(), garbage.size()));
    ASSERT_TRUE(malformed.send_key(68, true));

    ASSERT_TRUE(run.fence());
    EXPECT_TRUE(malformed.wait_closed());
    EXPECT_EQ(run.inputs, 0U);

    ipc::InputSender fresh;
    run.bind(fresh, run.token());
    ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(fresh));
    EXPECT_EQ(run.inputs, 1U);
    run.stop();
}

TEST(WirelessAudioRuntime, ManagedFailedTokenGenerationKeepsInputClosedUntilTheNextOpen) {
    constexpr std::uint64_t kRecoveredToken = 0x5152535455565758ULL;
    std::atomic<bool> fail_token{true};
    ManagedUiRun run;
    run.f.screen_token_source = [&] {
        return fail_token.load() ? 0ULL : kRecoveredToken;
    };
    ASSERT_NO_FATAL_FAILURE(run.start());
    auto video = run.connect_video();
    ASSERT_TRUE(video.has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));
    EXPECT_EQ(run.token(), 0ULL);

    ipc::InputSender unbound;
    ipc::InputSender guessed;
    run.bind(unbound, 0);
    run.bind(guessed, 1);
    ASSERT_TRUE(unbound.send(ipc::KeyEvent{68, true}).has_value());
    ASSERT_TRUE(guessed.send(ipc::KeyEvent{68, true}).has_value());
    for (int i = 0; i < 5; ++i) ASSERT_TRUE(run.fence());
    EXPECT_EQ(run.inputs, 0U);

    fail_token.store(false);
    ASSERT_TRUE(run.f.consumer_client->set_screen_visible(false).has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::native));
    EXPECT_EQ(run.inputs, 0U);
    ASSERT_TRUE(run.f.consumer_client->set_screen_visible(true).has_value());
    ASSERT_TRUE(run.focus(proto::VideoFocusMode::projected));
    EXPECT_EQ(run.token(), kRecoveredToken);

    ipc::InputSender fresh;
    run.bind(fresh, run.token());
    ASSERT_NO_FATAL_FAILURE(run.expect_only_forwarded(fresh));
    EXPECT_EQ(run.inputs, 1U);
    run.stop();
}

TEST(WirelessAudioRuntime, IdrRecoveryRequestIsRefusedUnlessVideoProjects) {
    RuntimeFixture f;
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    const auto refused = [&f] {
        const auto answer = f.consumer_client->request_idr_recovery();
        return !answer && answer.error().code() == aa::ErrorCode::session_illegal_transition;
    };
    EXPECT_TRUE(refused());

    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    // Pings promote the session once its bootstrap confirmation lands.
    std::int64_t ping = 100;
    for (const auto until = Clock::now() + 2s; Clock::now() < until && !f.wait_session_active(20ms);) {
        ASSERT_TRUE(phone.value()->send_msg(0, proto::encode(proto::PingRequest{++ping, false, {}}).value()));
        (void)phone.value()->recv_msg(250ms);
    }
    ASSERT_TRUE(f.wait_session_active(100ms));
    ASSERT_TRUE(f.consumer_client->request_idr_recovery());

    f.degrade_on_turn.store(true);
    ASSERT_TRUE(f.wait_session_degraded());
    EXPECT_TRUE(refused());

    f.wired.up.store(true);
    EXPECT_TRUE(f.consumer_client->request_idr_recovery());
    f.wired.up.store(false);

    EXPECT_TRUE(f.consumer_client->stop_projection());
    phone.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

// #245: with no named phone the run admits whichever approved phone the helper observes
// (BusClient::reconnect_observed) and hands that identity to the supervisor's keep predicate.
TEST(WirelessAudioRuntime, ObservedAdmissionHandsTheAdmittedPhoneToTheSupervisor) {
    // Declared before the fixture: its destructor joins the runtime thread, which calls
    // keep_running, so these outlive every call even when an assertion returns early.
    std::mutex kept_mutex;
    std::vector<std::optional<aa::trust::TransportIdentity>> kept;
    RuntimeFixture f;
    f.admit_observed = true;
    f.keep_running = [&](ipc::StateSnapshot, const std::optional<aa::trust::TransportIdentity>& admitted) {
        std::lock_guard lock(kept_mutex);
        kept.push_back(admitted);
        return true;
    };
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    EXPECT_EQ(f.backend->reconnect_calls(), 1U);
    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    // The live session's turns hand the keep predicate the phone the helper observed.
    const auto until = Clock::now() + 2s;
    bool handed = false;
    while (!handed && Clock::now() < until) {
        {
            std::lock_guard lock(kept_mutex);
            handed = !kept.empty() && kept.back() == std::optional{f.identity};
        }
        if (!handed) std::this_thread::sleep_for(5ms);
    }
    EXPECT_TRUE(handed);
    {
        std::lock_guard lock(kept_mutex);
        EXPECT_TRUE(std::ranges::none_of(kept, [&](const auto& admitted) {
            return admitted && *admitted != f.identity;
        }));
    }
    phone.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

// #245: an observed phone the store does not approve is never reconnected or authorized.
TEST(WirelessAudioRuntime, ObservedAdmissionRefusesAnUnapprovedPhone) {
    RuntimeFixture f;
    f.admit_observed = true;
    // The store approves another phone; the helper observes 12:34:56:78:9A:BC.
    f.identity = aa::trust::WirelessIdentity{"12:34:56:78:9A:BE", "12:34:56:78:9A:BD"};
    f.keep_running = [](ipc::StateSnapshot, const std::optional<aa::trust::TransportIdentity>&) { return true; };
    testing::internal::CaptureStderr();
    f.start();
    const bool authorized = f.backend && f.backend->wait_authorized(1, 1s);
    const auto reconnects = f.backend ? f.backend->reconnect_calls() : 99U;
    const int exit_code = f.stop_and_join();
    const auto output = testing::internal::GetCapturedStderr();
    EXPECT_FALSE(authorized);
    EXPECT_EQ(reconnects, 0U);
    EXPECT_EQ(exit_code, 0);
    EXPECT_NE(output.find("approved wireless admission"), std::string::npos) << output;
}

TEST(WirelessAudioRuntime, DeclaredProviderStartsSilentAndDeliversALateFixOverTls) {
    RuntimeFixture f;
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    aa::core::Location fix{aa::core::Location::now_ms(), -123456789, 1234567890, 1234};
    const auto push = [&] {
        return f.consumer_client->push_location({{"latitude_e7", std::to_string(fix.latitude_e7)},
            {"longitude_e7", std::to_string(fix.longitude_e7)}, {"accuracy_mm", "1234"},
            {"monotonic_ms", std::to_string(fix.monotonic_ms)}});
    };
    ASSERT_TRUE(f.consumer_client->set_location_provider(true));
    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    EXPECT_EQ(phone.value()->advertised_sensors,
              (std::vector{proto::SensorKind::night_mode, proto::SensorKind::driving_status,
                           proto::SensorKind::location}));
    ASSERT_TRUE(phone.value()->send_msg(0,
        proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{105}}).value()));
    ASSERT_TRUE(phone.value()->send_msg(105, {std::byte{0x80}, std::byte{1}, std::byte{8},
        std::byte{1}, std::byte{16}, std::byte{0}}));
    const auto expect_sensor = [&](const std::vector<std::byte>& expected) {
        for (int i = 0; i < 64; ++i) {
            const auto message = phone.value()->recv_msg(3s);
            ASSERT_TRUE(message);
            if (message.value().channel != 105) continue;
            EXPECT_EQ(message.value().payload, expected);
            return;
        }
        FAIL() << "Missing sensor message";
    };
    ASSERT_NO_FATAL_FAILURE(expect_sensor(proto::encode_sensor_response(true).value()));
    // A ping round trip fences the subscription without a receive timeout.
    ASSERT_TRUE(phone.value()->send_msg(0, proto::encode(proto::PingRequest{123, false, {}}).value()));
    bool pong = false;
    for (int i = 0; i < 64 && !pong; ++i) {
        const auto message = phone.value()->recv_msg(3s);
        ASSERT_TRUE(message);
        ASSERT_NE(message.value().channel, 105);
        if (message.value().channel == 0) {
            const auto reply = proto::decode_ping_response(message.value().payload);
            pong = reply && reply.value().timestamp == 123;
        }
    }
    ASSERT_TRUE(pong);
    fix.monotonic_ms = aa::core::Location::now_ms() - 1;  // Leave room for the next fix in the same tick.
    ASSERT_TRUE(push());
    ASSERT_NO_FATAL_FAILURE(expect_sensor(proto::encode_location_batch(fix).value()));
    fix.latitude_e7++;
    fix.monotonic_ms = aa::core::Location::now_ms();
    ASSERT_TRUE(push());
    ASSERT_NO_FATAL_FAILURE(expect_sensor(proto::encode_location_batch(fix).value()));
    EXPECT_TRUE(f.consumer_client->stop_projection());
    phone.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

// #431: the saved driving_limits reaches a wireless session. With it on, driving
// status is not offered and the client's speed is sent; the touchscreen stays.
TEST(WirelessAudioRuntime, SavedDrivingLimitsDecideTheStatusOfferAndTheSpeed) {
    for (const bool limits : {true, false}) {
        SCOPED_TRACE(limits ? "on" : "off");
        RuntimeFixture f;
        f.runtime_settings.emplace(ipc::RuntimeSettings::Defaults{});
        ASSERT_TRUE(f.runtime_settings->set("driving_limits", limits ? "on" : "off"));
        ASSERT_NO_FATAL_FAILURE(f.start());
        ASSERT_TRUE(f.backend->wait_authorized(1));
        ASSERT_TRUE(f.consumer_client->set_location_provider(true));
        auto phone = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone);
        ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
        std::vector sensors{proto::SensorKind::night_mode, proto::SensorKind::location};
        if (!limits) sensors.insert(sensors.begin() + 1, proto::SensorKind::driving_status);
        EXPECT_EQ(phone.value()->advertised_sensors, sensors);
        EXPECT_TRUE(phone.value()->touchscreen);

        aa::core::Location fix{aa::core::Location::now_ms(), -123456789, 1234567890, 1234};
        fix.speed_mm_s = 15000;
        ASSERT_TRUE(f.consumer_client->push_location({{"latitude_e7", std::to_string(fix.latitude_e7)},
            {"longitude_e7", std::to_string(fix.longitude_e7)}, {"accuracy_mm", "1234"},
            {"speed_mm_s", "15000"}, {"monotonic_ms", std::to_string(fix.monotonic_ms)}}));
        ASSERT_TRUE(phone.value()->send_msg(0,
            proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{105}}).value()));
        ASSERT_TRUE(phone.value()->send_msg(105, {std::byte{0x80}, std::byte{1}, std::byte{8},
            std::byte{1}, std::byte{16}, std::byte{0}}));
        std::vector<std::vector<std::byte>> sent;
        for (int i = 0; i < 64 && sent.size() < 2; ++i) {
            auto message = phone.value()->recv_msg(3s);
            ASSERT_TRUE(message);
            if (message.value().channel == 105) sent.push_back(std::move(message.value().payload));
        }
        ASSERT_EQ(sent.size(), 2U);
        EXPECT_EQ(sent[0], proto::encode_sensor_response(true).value());
        if (!limits) fix.speed_mm_s.reset();
        EXPECT_EQ(sent[1], proto::encode_location_batch(fix).value());
        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone.value()->close();
        EXPECT_EQ(f.stop_and_join(), 0);
    }
}

// #221 review P2-1 / P2-3: the stored mode answers the phone's night-mode
// request; a SetDayNight before the sensor channel is open and requested puts
// nothing on channel 105, and one after it sends exactly one batch.
TEST(WirelessAudioRuntime, DayNightAnswersTheRequestAndGoesLiveOnlyAfterIt) {
    constexpr std::uint8_t kSensors = 105;
    RuntimeFixture f;
    f.day_night.emplace();
    ASSERT_TRUE(f.day_night->set("night"));
    ASSERT_NO_FATAL_FAILURE(f.start());
    ASSERT_TRUE(f.backend->wait_authorized(1));
    auto phone = PhonePeer::connect(f.port);
    ASSERT_TRUE(phone);
    ASSERT_NO_FATAL_FAILURE(phone.value()->handshake_and_open_av());
    EXPECT_EQ(phone.value()->advertised_sensors,
              (std::vector{proto::SensorKind::night_mode, proto::SensorKind::driving_status}));
    EXPECT_EQ(phone.value()->touchscreen,
              (proto::TouchscreenSize{phone.value()->offered_video.front().width,
                                      phone.value()->offered_video.front().height}));
    // What the receiver sends on the sensor channel within `settle` plus one
    // ping round trip (a receive timeout would close the test transport).
    std::int64_t ping_id = 100;
    const auto sensor_messages = [&](std::chrono::milliseconds settle) {
        std::vector<std::vector<std::byte>> out;
        std::this_thread::sleep_for(settle);
        const auto id = ++ping_id;
        EXPECT_TRUE(phone.value()->send_msg(0, proto::encode(proto::PingRequest{id, false, {}}).value()));
        for (int i = 0; i < 64; ++i) {
            auto message = phone.value()->recv_msg(3s);
            if (!message) { ADD_FAILURE() << "no ping reply"; break; }
            if (message.value().channel == kSensors) out.push_back(message.value().payload);
            if (message.value().channel != 0) continue;
            if (const auto pong = proto::decode_ping_response(message.value().payload);
                pong && pong.value().timestamp == id) break;
        }
        return out;
    };

    // Session up, sensor channel neither open nor requested: stored, not sent.
    ASSERT_TRUE(f.consumer_client->set_day_night("day"));
    ASSERT_TRUE(f.consumer_client->set_day_night("night"));
    EXPECT_TRUE(sensor_messages(300ms).empty());

    ASSERT_TRUE(phone.value()->send_msg(0,
        proto::encode(proto::ChannelOpenRequest{0, proto::ServiceKey{kSensors}}).value()));
    ASSERT_TRUE(f.consumer_client->set_day_night("day"));
    EXPECT_TRUE(sensor_messages(300ms).empty()) << "opened but not requested";

    const std::vector<std::byte> request{std::byte{0x80}, std::byte{0x01}, std::byte{0x08},
        std::byte{0x0a}, std::byte{0x10}, std::byte{0x00}};
    ASSERT_TRUE(phone.value()->send_msg(kSensors, request));
    auto answered = sensor_messages(300ms);
    ASSERT_EQ(answered.size(), 2U);
    EXPECT_EQ(answered[0], proto::encode_sensor_response(true).value());
    EXPECT_EQ(answered[1], proto::encode_night_mode_batch(false).value());

    for (const bool night : {true, false}) {
        ASSERT_TRUE(f.consumer_client->set_day_night(night ? "night" : "day"));
        const auto live = sensor_messages(300ms);
        ASSERT_EQ(live.size(), 1U) << night;
        EXPECT_EQ(live[0], proto::encode_night_mode_batch(night).value());
    }
    const auto status = f.consumer_client->get_day_night();
    ASSERT_TRUE(status);
    EXPECT_EQ(status.value().at("mode"), "day");
    EXPECT_EQ(status.value().at("source"), "consumer");
    EXPECT_TRUE(f.consumer_client->stop_projection());
    phone.value()->close();
    EXPECT_EQ(f.stop_and_join(), 0);
}

TEST(WirelessAudioRuntime, ReconnectWithInFlightSessionOneSinkWriteIsolatesEpochTwo) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    std::size_t entered = 0;
    std::size_t completed = 0;
    std::size_t opened = 0;
    {
        RuntimeFixture f;
        f.diagnostic_timing = true;
        f.gate->block_first_write = true;
        f.gate->fail_first_write = true;
        f.gate->populate_playback_slot = true;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        // Session 1 sends timestamp 2.0s which blocks inside GatedSink::write().
        {
            auto p1_res = PhonePeer::connect(f.port);
            ASSERT_TRUE(p1_res);
            auto p1 = std::move(p1_res).value();
            ASSERT_NO_FATAL_FAILURE(p1->handshake_and_open_av(-7));
            ASSERT_TRUE(p1->send_msg(100, av_data_msg(2'000'000'000ULL, pcm_50ms())));
            ASSERT_TRUE(p1->wait_audio_ack(-7));
            ASSERT_TRUE(f.gate->wait_entered(1));
            p1->close();
        }

        // Wait for Runtime to retire Session 1 and re-open listener for Session 2.
        ASSERT_TRUE(f.backend->wait_authorized(2));
        auto p2_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(p2_res);
        auto p2 = std::move(p2_res).value();
        // Reuse the same AV session ID (-7) across reconnect.
        ASSERT_NO_FATAL_FAILURE(p2->handshake_and_open_av(-7));

        // Send an EARLIER timestamp (1.0s < 2.0s) in Session 2 and wait until Session 2
        // has actually admitted PCM (ACK -7 delivered) while Session 1's failing write is
        // still held in GatedSink::write(), then release write 1 to fail and trigger reopen.
        ASSERT_TRUE(p2->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(p2->wait_audio_ack(-7, 5s));
        f.gate->release();
        ASSERT_TRUE(f.audio_worker->wait_idle(Clock::now() + 2s));
        {
            std::unique_lock lock(f.gate->mutex);
            ASSERT_TRUE(
                f.gate->cv.wait_for(lock, 2s, [&] { return f.gate->writes_completed >= 1U; }));
            entered = f.gate->writes_entered;
            completed = f.gate->writes_completed;
            opened = f.gate->sinks_opened;
        }
        EXPECT_FALSE(f.audio_worker->failure().has_value());
        EXPECT_TRUE(f.consumer_client->stop_projection());
        p2->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("reconnect_epoch", output);

    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_GE(opened, 2U);
    EXPECT_EQ(entered, 2U);
    EXPECT_EQ(completed, 1U);

    // Both links reuse the phone's AV session ID and message sequence.
    // The receiver-assigned link session keeps the two ACK joins distinct.
    std::vector<std::string> ingress;
    std::vector<std::string> acks;
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with("{\"event\":\"audio_ingress\",")) {
            ingress.push_back(line);
        } else if (line.starts_with("{\"event\":\"av_ack\",\"role\":1,")
                   && line.find("\"ack_for\":0,") != std::string::npos) {
            acks.push_back(line);
        }
    }
    ASSERT_EQ(ingress.size(), 2U) << output;
    ASSERT_EQ(acks.size(), 2U) << output;
    constexpr std::string_view sequence_key = "\"message_sequence\":";
    const auto start = ingress[0].find(sequence_key);
    ASSERT_NE(start, std::string::npos);
    const auto sequence = ingress[0].substr(start, ingress[0].find(',', start) - start + 1);
    for (std::size_t i = 0; i < ingress.size(); ++i) {
        const auto link = "\"link_session\":" + std::to_string(i + 1) + ",";
        EXPECT_NE(ingress[i].find(link), std::string::npos) << ingress[i];
        EXPECT_NE(acks[i].find(link), std::string::npos) << acks[i];
        EXPECT_NE(ingress[i].find(sequence), std::string::npos) << ingress[i];
        EXPECT_NE(acks[i].find(sequence), std::string::npos) << acks[i];
    }
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
}

// #230 review P3-1: the production wireless worker (lossless playout, credit
// window 4) through the real runtime. The phone keeps 4 chunks in flight; each
// is acknowledged on receipt while the sink blocks, since the lossless queue
// has room for them.
constexpr std::uint32_t kLosslessWindow = audio::kWirelessCreditWindow;

// Sends `count` 50 ms chunks from `first_ns` without waiting, as a phone holding
// that many permits may, then waits for all their acks.
void send_window(PhonePeer& phone, std::uint64_t first_ns, std::uint32_t count,
                 std::int32_t session_id = -7) {
    for (std::uint32_t k = 0; k < count; ++k) {
        ASSERT_TRUE(phone.send_msg(100, av_data_msg(first_ns + k * 50'000'000ULL, pcm_50ms())));
    }
    for (std::uint32_t k = 0; k < count; ++k) {
        ASSERT_TRUE(phone.wait_audio_ack(session_id)) << "ack " << k + 1 << " of " << count;
    }
}

// A write that fails (after blocking) drops and reopens the sink (#60) while the
// phone holds the whole window; the window keeps flowing after the reopen.
TEST(WirelessAudioRuntime, LosslessWindowFourWriteErrorBypassReopensAndResumes) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    std::size_t opened = 0;
    std::size_t completed = 0;
    bool failed = true;
    bool lossless = false;
    {
        RuntimeFixture f;
        f.credit_window = kLosslessWindow;
        f.gate->block_first_write = true;
        f.gate->fail_first_write = true;
        f.gate->populate_playback_slot = true;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s));
        lossless = f.audio_worker->lossless();
        ASSERT_TRUE(f.backend->wait_authorized(1));
        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        // The whole window while write 1 blocks: every chunk acknowledged on receipt.
        ASSERT_NO_FATAL_FAILURE(send_window(*phone, 1'000'000'000ULL, kLosslessWindow));
        ASSERT_TRUE(f.gate->wait_entered(1));
        f.gate->release(); // write 1 fails: bypass, reopen
        {
            std::unique_lock lock(f.gate->mutex);
            ASSERT_TRUE(f.gate->cv.wait_for(lock, 5s, [&] { return f.gate->sinks_opened >= 2U; }));
        }
        // After the reopen the phone sends a whole window again, and it plays.
        ASSERT_NO_FATAL_FAILURE(send_window(*phone, 2'000'000'000ULL, kLosslessWindow));
        ASSERT_TRUE(f.audio_worker->wait_idle(Clock::now() + 3s));
        {
            std::unique_lock lock(f.gate->mutex);
            (void)f.gate->cv.wait_for(lock, 2s, [&] { return f.gate->writes_completed >= 1U; });
            opened = f.gate->sinks_opened;
            completed = f.gate->writes_completed;
        }
        failed = f.audio_worker->failure().has_value();
        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("lossless_w4_bypass", output);

    EXPECT_TRUE(lossless);
    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_FALSE(failed);
    EXPECT_GE(opened, 2U);
    EXPECT_GE(completed, 1U);
    EXPECT_NE(output.find("\"event\":\"audio_stall_bypass\""), std::string::npos) << output;
    EXPECT_EQ(output.find("ipc_queue_full"), std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
}

// Longest answer to GetState while the condition holds, or an hour if one failed.
template <typename While>
Clock::duration slowest_bus_answer(RuntimeFixture& f, While&& more) {
    Clock::duration slowest{};
    unsigned answers = 0;
    while (more()) {
        const auto asked = Clock::now();
        if (!f.consumer_client->get_state()) return 1h;
        slowest = std::max(slowest, Clock::now() - asked);
        ++answers;
        std::this_thread::sleep_for(10ms);
    }
    return answers > 5 ? slowest : 1h;
}

// #520: the replacement sink hangs while the phone keeps sending audio. D-Bus
// still answers, and at the limit the run ends without waiting for the thread.
TEST(WirelessAudioRuntime, HungSinkReopenKeepsAnsweringTheBus) {
    StdoutCapture capture;
    int exit_code = -1;
    Clock::duration slowest{};
    Clock::duration took{};
    {
        RuntimeFixture f;
        f.credit_window = kLosslessWindow;
        f.open_limit = 2s;
        f.gate->fail_first_write = true;
        f.keep_running = [](const auto&, const auto&) { return true; };
        std::promise<void> release;
        std::atomic<unsigned> opens{0};
        f.custom_open = [&, released = release.get_future().share()](const audio::RouterConfig& config) {
            // Bounded only so that a regression fails instead of hanging.
            if (++opens > 1) { (void)released.wait_for(15s); }
            return make_gated_router(f.gate)(config);
        };
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 30s));
        ASSERT_TRUE(f.backend->wait_authorized(1));
        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        const auto until = Clock::now() + 5s;
        while (opens.load() < 2 && Clock::now() < until) { std::this_thread::sleep_for(2ms); }
        ASSERT_EQ(opens.load(), 2U);
        const auto began = Clock::now();
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms())));
        slowest = slowest_bus_answer(f, [&] { return Clock::now() < began + 1500ms; });
        exit_code = f.join_runtime();
        took = Clock::now() - began;
        release.set_value();
        phone->close();
    }
    const auto output = capture.stop();
    EXPECT_LT(slowest, 700ms);
    EXPECT_LT(took, 2s + wr::kAudioStopLimit - 1s);
    EXPECT_EQ(exit_code, 1) << output;
}

// #520: the sink fails, and opening its replacement never returns. A stop still
// ends the run, answering D-Bus meanwhile, reports the audio timeout, and leaves
// the worker to its owner.
TEST(WirelessAudioRuntime, HungSinkReopenDoesNotBlockTheEndOfTheRun) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    Clock::duration took{};
    Clock::duration slowest{};
    bool worker_left = false;
    {
        RuntimeFixture f;
        f.keep_running = [](const auto&, const auto&) { return true; };
        f.gate->fail_first_write = true;
        std::promise<void> release;
        std::atomic<unsigned> opens{0};
        f.custom_open = [&, released = release.get_future().share()](const audio::RouterConfig& config) {
            // Bounded only so that a regression fails instead of hanging.
            if (++opens > 1) { (void)released.wait_for(15s); }
            return make_gated_router(f.gate)(config);
        };
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 30s));
        ASSERT_TRUE(f.backend->wait_authorized(1));
        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        const auto until = Clock::now() + 5s;
        while (opens.load() < 2 && Clock::now() < until) { std::this_thread::sleep_for(2ms); }
        ASSERT_EQ(opens.load(), 2U);
        const auto began = Clock::now();
        wr::running.store(false);
        slowest = slowest_bus_answer(f, [&] { return Clock::now() < began + wr::kAudioStopLimit - 1s; });
        exit_code = f.join_runtime();
        took = Clock::now() - began;
        worker_left = !f.audio_worker->thread_exited();
        release.set_value();
        phone->close();
    }
    output = capture.stop();
    EXPECT_LT(slowest, 700ms);
    EXPECT_LT(took, wr::kAudioStopLimit + 3s);
    EXPECT_TRUE(worker_left);
    EXPECT_EQ(exit_code, 1) << output;
    EXPECT_NE(output.find("audio_finish"), std::string::npos) << output;
}

// A reconnect while session 1's window is queued behind a blocked (then failing)
// write: session 2 starts with the whole window again and none of it is refused.
TEST(WirelessAudioRuntime, LosslessWindowFourReconnectGivesTheNewSessionItsWholeWindow) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    std::size_t opened = 0;
    std::size_t completed = 0;
    bool failed = true;
    {
        RuntimeFixture f;
        f.credit_window = kLosslessWindow;
        f.gate->block_first_write = true;
        f.gate->fail_first_write = true;
        f.gate->populate_playback_slot = true;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s));
        ASSERT_TRUE(f.audio_worker->lossless());
        ASSERT_TRUE(f.backend->wait_authorized(1));
        {
            auto p1_res = PhonePeer::connect(f.port);
            ASSERT_TRUE(p1_res);
            auto p1 = std::move(p1_res).value();
            ASSERT_NO_FATAL_FAILURE(p1->handshake_and_open_av(-7));
            ASSERT_NO_FATAL_FAILURE(send_window(*p1, 2'000'000'000ULL, kLosslessWindow));
            ASSERT_TRUE(f.gate->wait_entered(1));
            p1->close();
        }
        ASSERT_TRUE(f.backend->wait_authorized(2));
        auto p2_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(p2_res);
        auto p2 = std::move(p2_res).value();
        ASSERT_NO_FATAL_FAILURE(p2->handshake_and_open_av(-7));
        // Earlier timestamps than session 1's, the whole window, while its write still blocks.
        ASSERT_NO_FATAL_FAILURE(send_window(*p2, 1'000'000'000ULL, kLosslessWindow));
        f.gate->release();
        ASSERT_TRUE(f.audio_worker->wait_idle(Clock::now() + 3s));
        {
            std::unique_lock lock(f.gate->mutex);
            ASSERT_TRUE(f.gate->cv.wait_for(lock, 2s, [&] { return f.gate->writes_completed >= 1U; }));
            opened = f.gate->sinks_opened;
            completed = f.gate->writes_completed;
        }
        failed = f.audio_worker->failure().has_value();
        EXPECT_TRUE(f.consumer_client->stop_projection());
        p2->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("lossless_w4_reconnect", output);

    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_FALSE(failed);
    EXPECT_GE(opened, 2U);
    EXPECT_GE(completed, 1U);
    EXPECT_EQ(output.find("ipc_queue_full"), std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
}

// AV_STOP while the window is queued behind a blocked write: the accepted audio
// plays out (#228), nothing is discarded, and the next stream gets its whole
// window back at once, also acknowledged on receipt (review P2-1).
TEST(WirelessAudioRuntime, LosslessWindowFourStopPlaysOutAndTheNextStreamGetsItsWindow) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    bool failed = true;
    std::size_t completed = 0;
    {
        RuntimeFixture f;
        f.credit_window = kLosslessWindow;
        f.gate->block_first_write = true;
        f.gate->populate_playback_slot = true;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s));
        ASSERT_TRUE(f.audio_worker->lossless());
        ASSERT_TRUE(f.backend->wait_authorized(1));
        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));
        ASSERT_NO_FATAL_FAILURE(send_window(*phone, 1'000'000'000ULL, kLosslessWindow));
        ASSERT_TRUE(f.gate->wait_entered(1));
        ASSERT_TRUE(phone->send_msg(100, proto::encode(proto::AvSinkStop{}).value()));
        ASSERT_TRUE(phone->send_msg(100, proto::encode(proto::AvSinkStart{-7, 0}).value()));
        ASSERT_NO_FATAL_FAILURE(send_window(*phone, 2'000'000'000ULL, kLosslessWindow));
        f.gate->release();
        ASSERT_TRUE(f.audio_worker->wait_idle(Clock::now() + 3s));
        {
            std::unique_lock lock(f.gate->mutex);
            ASSERT_TRUE(f.gate->cv.wait_for(lock, 2s, [&] { return f.gate->writes_completed >= 2U; }));
            completed = f.gate->writes_completed;
        }
        failed = f.audio_worker->failure().has_value();
        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("lossless_w4_stop", output);

    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_FALSE(failed);
    EXPECT_GE(completed, 2U);
    EXPECT_EQ(output.find("\"event\":\"audio_stop_discarded\""), std::string::npos) << output;
    EXPECT_EQ(output.find("ipc_queue_full"), std::string::npos) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
}

TEST(WirelessAudioRuntime, AckSendDropRetiresRecoverablyWhileOwnerCancelCleanAndWorkerFailureFails) {
    // 1. Direct ACK send() failures (both inside poll() checkpoint and outside poll()) with
    //    live peer connections retire recoverably via defer(), while owner cancellation with a
    //    live pending ACK stops cleanly with exit code 0.
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    std::size_t reconnects = 0;
    std::atomic<int> inject_phase{0};
    std::atomic<int> active_after_phase{0};
    std::atomic<bool> saw_in_poll_inject{false};
    std::atomic<bool> saw_out_poll_inject{false};
    std::atomic<bool> saw_live_cancel_inject{false};
    std::atomic<bool> in_poll_error_consumed{false};
    std::atomic<bool> out_poll_error_consumed{false};
    std::atomic<int> in_poll_service_code{-1};
    std::atomic<int> out_poll_service_code{-1};
    std::atomic<int> cancel_service_code{-1};
    {
        RuntimeFixture f;
        f.drift_rules = true; // a withheld credit (see RuntimeFixture::drift_rules)
        f.gate->block_first_write = true;
        auto on_before = [&](app::WiredSession& session, bool in_poll) {
            const int p = inject_phase.load();
            if (p == 1 && in_poll) {
                int expected = 1;
                if (inject_phase.compare_exchange_strong(expected, 0)) {
                    f.gate->release();
                    if (f.audio_worker->wait_idle(Clock::now() + 2s) &&
                        f.audio_worker->has_completed_for_test()) {
                        saw_in_poll_inject.store(true);
                        active_after_phase.store(1);
                        session.fail_next_send_for_test(aa::Error{aa::ErrorCode::transport_io});
                    }
                }
            } else if (p == 2 && !in_poll && f.audio_worker->has_completed_for_test()) {
                int expected = 2;
                if (inject_phase.compare_exchange_strong(expected, 0)) {
                    saw_out_poll_inject.store(true);
                    active_after_phase.store(2);
                    session.fail_next_send_for_test(aa::Error{aa::ErrorCode::transport_io});
                }
            } else if (p == 3 && f.audio_worker->has_completed_for_test()) {
                int expected = 3;
                if (inject_phase.compare_exchange_strong(expected, 0)) {
                    saw_live_cancel_inject.store(true);
                    active_after_phase.store(3);
                    wr::running.store(false);
                    session.request_stop();
                }
            }
        };
        auto on_after = [&](app::WiredSession& session, bool,
                            const aa::core::Result<void>& serviced) {
            const int phase = active_after_phase.exchange(0);
            if (phase == 1) {
                in_poll_error_consumed.store(!session.has_pending_send_error_for_test());
                if (!serviced) {
                    in_poll_service_code.store(static_cast<int>(serviced.error().code()));
                }
            } else if (phase == 2) {
                out_poll_error_consumed.store(!session.has_pending_send_error_for_test());
                if (!serviced) {
                    out_poll_service_code.store(static_cast<int>(serviced.error().code()));
                }
            } else if (phase == 3) {
                if (!serviced) {
                    cancel_service_code.store(static_cast<int>(serviced.error().code()));
                }
            }
        };
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s, on_before, on_after));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        // Phase A (in_poll == true): p1 stays connected while chunk 3's deferred ACK send() fails.
        auto p1_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(p1_res);
        auto p1 = std::move(p1_res).value();
        ASSERT_NO_FATAL_FAILURE(p1->handshake_and_open_av(-7));
        ASSERT_TRUE(p1->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(p1->wait_audio_ack(-7));
        ASSERT_TRUE(f.gate->wait_entered(1));
        ASSERT_TRUE(p1->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(p1->wait_audio_ack(-7));
        ASSERT_TRUE(p1->send_msg(100, av_data_msg(1'100'000'000ULL, pcm_50ms())));
        const auto deferred_count = [&] {
            const auto snap = f.audio_worker->credit_observation_for_test();
            return snap.size > 0 ? snap.events[snap.size - 1].worker.roles[0].deferred : std::size_t{0};
        };
        const auto defer_deadline = Clock::now() + 2s;
        while (Clock::now() < defer_deadline && deferred_count() < 1U) {
            std::this_thread::sleep_for(2ms);
        }
        ASSERT_GE(deferred_count(), 1U);
        inject_phase.store(1);
        ASSERT_TRUE(f.backend->wait_authorized(2));
        EXPECT_FALSE(p1->wait_audio_ack(-7, 50ms).has_value());
        p1->close();

        // Phase B (in_poll == false): p2 stays connected while immediate ACK send() fails outside poll().
        auto p2_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(p2_res);
        auto p2 = std::move(p2_res).value();
        ASSERT_NO_FATAL_FAILURE(p2->handshake_and_open_av(-8));
        inject_phase.store(2);
        ASSERT_TRUE(p2->send_msg(100, av_data_msg(1'200'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(f.backend->wait_authorized(3));
        EXPECT_FALSE(p2->wait_audio_ack(-8, 50ms).has_value());
        p2->close();

        // Phase C (live pending ACK + owner cancellation): p3 stays connected, pending ACK hits
        // ErrorCode::cancelled with running == false -> clean exit 0.
        auto p3_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(p3_res);
        auto p3 = std::move(p3_res).value();
        ASSERT_NO_FATAL_FAILURE(p3->handshake_and_open_av(-9));
        reconnects = f.backend->reconnect_calls();
        inject_phase.store(3);
        ASSERT_TRUE(p3->send_msg(100, av_data_msg(1'300'000'000ULL, pcm_50ms())));
        exit_code = f.join_runtime();
        EXPECT_FALSE(p3->wait_audio_ack(-9, 50ms).has_value());
        p3->close();
    }
    output = capture.stop();
    EXPECT_TRUE(saw_in_poll_inject.load());
    EXPECT_TRUE(saw_out_poll_inject.load());
    EXPECT_TRUE(saw_live_cancel_inject.load());
    EXPECT_TRUE(in_poll_error_consumed.load());
    EXPECT_TRUE(out_poll_error_consumed.load());
    EXPECT_EQ(in_poll_service_code.load(), static_cast<int>(aa::ErrorCode::transport_io));
    EXPECT_EQ(out_poll_service_code.load(), static_cast<int>(aa::ErrorCode::transport_io));
    EXPECT_EQ(cancel_service_code.load(), static_cast<int>(aa::ErrorCode::cancelled));
    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_GE(reconnects, 3U);
    EXPECT_EQ(output.find("audio_sink_failure"), std::string::npos) << output;

    // 2. Direct Runtime branches: clean owner/deadline cancellation (exit 0 / not failed)
    //    versus latched worker failure (audio_sink_failure JSON + failed = true).
    TempDir unit_dir;
    aa::trust::ApprovedPhoneStore trust{unit_dir.path / "approved-phones.json"};
    wiredtest::CaptureSink dcapture;
    aa::diagnostics::Diagnostics diags{dcapture};
    ASSERT_TRUE(trust.load());
    const aa::trust::TransportIdentity wid{
        aa::trust::WirelessIdentity{"12:34:56:78:9A:BC", "12:34:56:78:9A:BD"}};
    ASSERT_TRUE(trust.approve(wid));

    const char* dbus_addr = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    ASSERT_NE(dbus_addr, nullptr);
    auto helper = helper::BusClient::private_bus_for_test(dbus_addr, trust);
    ASSERT_TRUE(helper);

    ss::SteadyClock sclock;
    aa::trust::SteadyClock tclock;
    aa::trust::PairingPolicy phones{trust, tclock};
    ipc::RandomPairingIdSource ids;

    auto gate = std::make_shared<SinkGate>();
    audio::AudioRenderWorker worker{
        wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
        make_gated_router(gate)};
    ASSERT_TRUE(worker.ready());
    wr::Media media{worker};
    app::WirelessReceiver wrx{{trust, sclock, diags}, *helper.value(), media.config()};
    auto bus = ipc::ControlBusService::start({ipc::current_uid()},
                                             {ids, phones, &wrx.confirmation()});
    ASSERT_TRUE(bus);
    auto vserv = ipc::VideoServer::listen(
        ipc::VideoSocketPath{(unit_dir.path / "v.sock").string()},
        ipc::VideoServerOptions{{}, ipc::current_uid()});
    ASSERT_TRUE(vserv);
    auto iserv = ipc::InputServer::listen(
        ipc::InputSocketPath{(unit_dir.path / "i.sock").string()},
        ipc::InputServerOptions{ipc::current_uid()});
    ASSERT_TRUE(iserv);

    // Expired deadline stops cleanly with exit code 0 (failed == false).
    wr::running.store(true);
    {
        StdoutCapture c;
        wr::Runtime rt{wrx, *helper.value(), bus.value(), vserv.value(), iserv.value(),
                       media, wid, Clock::now() - 1ms, std::nullopt, {}, std::nullopt};
        aa::tools::RunTotals totals;
        totals.input_dropped = 1;  // of an earlier projection of this process
        rt.totals = &totals;
        rt.queued_input.push(ipc::KeyEvent{3, true});
        EXPECT_EQ(rt.run(), 0);
        EXPECT_TRUE(totals.complete);
        EXPECT_TRUE(totals.tail_known);
        EXPECT_EQ(totals.input_dropped, 2U);
        EXPECT_EQ(totals.pictures_dropped, 0U);
        EXPECT_FALSE(rt.failed);
        EXPECT_FALSE(wr::running.load());
        const std::string clean_log = c.stop();
        EXPECT_NE(clean_log.find("\"event\":\"stopping\""), std::string::npos) << clean_log;
    }

    // Latched AudioRenderWorker failure sets failed = true and logs audio_sink_failure JSON.
    wr::running.store(true);
    {
        StdoutCapture c;
        audio::AudioRenderWorker bad_worker{
            wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
            make_gated_router(std::make_shared<SinkGate>())};
        ASSERT_TRUE(bad_worker.ready());
        wr::Media bad_media{bad_worker};
        wr::Runtime rt{wrx, *helper.value(), bus.value(), vserv.value(), iserv.value(),
                       bad_media, wid, Clock::now() + 10s, std::nullopt, {}, std::nullopt};
        aa::tools::RunTotals totals;
        rt.totals = &totals;
        const auto role = proto::ChannelRole::media_audio;
        bad_worker.invalidate(role, 55);
        ASSERT_TRUE(bad_worker.submit({{role, 55, {-1LL}}, wiredtest::pcm_unit()}, {role, 55, 55, 1}));
        ASSERT_TRUE(bad_worker.wait_idle(Clock::now() + 2s));
        ASSERT_TRUE(bad_worker.failure());
        EXPECT_TRUE(rt.service_audio_failure());
        EXPECT_TRUE(rt.failed);
        EXPECT_TRUE(rt.stopping);
        EXPECT_EQ(rt.run(), 1);
        EXPECT_TRUE(totals.complete);
        EXPECT_FALSE(totals.tail_known);
        const std::string err_log = c.stop();
        EXPECT_NE(err_log.find("\"detail\":\"audio_sink_failure\""), std::string::npos) << err_log;
        bad_worker.stop();
        (void)bad_worker.finish();
    }

    // #245: under the supervisor (keep_running set) the same failure ends only this run: the
    // process-wide flag the supervisor runs on stays set and the shared bus stays up.
    wr::running.store(true);
    {
        StdoutCapture c;
        audio::AudioRenderWorker bad_worker{
            wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
            make_gated_router(std::make_shared<SinkGate>())};
        ASSERT_TRUE(bad_worker.ready());
        wr::Media bad_media{bad_worker};
        wr::Runtime rt{wrx, *helper.value(), bus.value(), vserv.value(), iserv.value(),
                       bad_media, std::nullopt, Clock::now() + 10s, std::nullopt, {}, std::nullopt};
        rt.keep_running = [](ipc::StateSnapshot, const std::optional<aa::trust::TransportIdentity>&) {
            return true;
        };
        const auto role = proto::ChannelRole::media_audio;
        bad_worker.invalidate(role, 56);
        ASSERT_TRUE(bad_worker.submit({{role, 56, {-1LL}}, wiredtest::pcm_unit()}, {role, 56, 56, 1}));
        ASSERT_TRUE(bad_worker.wait_idle(Clock::now() + 2s));
        ASSERT_TRUE(bad_worker.failure());
        EXPECT_EQ(rt.run(), 1);
        EXPECT_TRUE(rt.failed);
        EXPECT_TRUE(wr::running.load()) << "a managed wireless failure stopped the supervisor";
        EXPECT_TRUE(bus.value().cycle(aa::core::Milliseconds{0}));
        const std::string err_log = c.stop();
        EXPECT_NE(err_log.find("\"detail\":\"audio_sink_failure\""), std::string::npos) << err_log;
        bad_worker.stop();
        (void)bad_worker.finish();
    }

    worker.stop();
    (void)worker.finish();
    bus.value().close();
}

TEST(WirelessAudioRuntime, StdoutBackpressureDuringSinkReopenAndBoundedTeardown) {
    wr::running.store(true);
    int pfd[2]{-1, -1};
    ASSERT_EQ(::pipe(pfd), 0);
    const int saved_stdout = ::dup(STDOUT_FILENO);
    ASSERT_GE(saved_stdout, 0);

    // Fill kernel pipe buffer before StdoutLog starts so its writer thread blocks in ::write.
    {
        const int flags = ::fcntl(pfd[1], F_GETFL);
        ASSERT_GE(flags, 0);
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
        std::vector<char> fill(4096, 'x');
        while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
    }

    ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
    ::close(pfd[1]);
    pfd[1] = -1;

    auto restore_fd = [&] {
        // Close read end first so any abandoned writer sees EPIPE and exits immediately.
        if (pfd[0] >= 0) {
            ::close(pfd[0]);
            pfd[0] = -1;
        }
        std::this_thread::sleep_for(20ms);
        ::dup2(saved_stdout, STDOUT_FILENO);
        ::close(saved_stdout);
    };

    auto gate = std::make_shared<SinkGate>();
    gate->block_first_write = true;
    gate->fail_first_write = true;

    std::chrono::milliseconds teardown_elapsed{9999};
    bool reopened = false;
    bool worker_stopped_ok = false;
    bool no_failure = false;

    {
        diag::StdoutLogScope logging{wr::running};
        // Pre-fill entry_capacity - 1 lines while STDOUT_FILENO pipe is full: entry #0
        // blocks in ::write(STDOUT_FILENO), publish_bypass_logs fills slot #4096, and
        // log_sink_selected("reopen") blocks inside StdoutLog::submit on slot #4097.
        {
            const std::string line(200, 'a');
            for (std::size_t i = 0; i + 1 < diag::StdoutLog::entry_capacity; ++i) {
                if (logging.log.submit(line)) break;
            }
        }

        audio::AudioRenderWorker worker{
            wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
            make_gated_router(gate)};
        worker_stopped_ok = worker.ready().has_value();

        const auto role = proto::ChannelRole::media_audio;
        worker.begin_session();
        worker.invalidate(role, 1);
        const bool submitted = worker.submit(
            {{role, 1, {1'000'000'000LL}}, pcm_50ms()}, {role, 1, 1, 1}).has_value();
        worker_stopped_ok = worker_stopped_ok && submitted && gate->wait_entered(1);

        // Release blocked failing write so worker reopens sink and calls log_sink_selected("reopen")
        // under StdoutLog backpressure while holding mutex_ until running becomes false.
        gate->release();
        const auto reopen_deadline = Clock::now() + 2s;
        while (Clock::now() < reopen_deadline) {
            {
                std::lock_guard lock(gate->mutex);
                if (gate->sinks_opened >= 2U) {
                    reopened = true;
                    break;
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        std::this_thread::sleep_for(20ms);

        // Runtime teardown sets running=false so StdoutLog shutdown wait finishes boundedly (~2s+2.2s).
        const auto t_stop = Clock::now();
        wr::running.store(false);
        worker.stop();
        no_failure = worker.finish().has_value() && !worker.failure().has_value();
        logging.log.finish(std::chrono::milliseconds{2200});
        teardown_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t_stop);
    }

    restore_fd();
    EXPECT_TRUE(worker_stopped_ok);
    EXPECT_TRUE(reopened);
    EXPECT_TRUE(no_failure);
    EXPECT_LT(teardown_elapsed.count(), 6000);
}

TEST(WirelessAudioRuntime, StdoutStalledDuringReopenResumesAdmissionAndAckAndHonorsDeadline) {
    wr::running.store(true);
    int pfd[2]{-1, -1};
    ASSERT_EQ(::pipe(pfd), 0);
    int saved_stdout = ::dup(STDOUT_FILENO);
    ASSERT_GE(saved_stdout, 0);

    {
        const int flags = ::fcntl(pfd[1], F_GETFL);
        ASSERT_GE(flags, 0);
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
        std::vector<char> fill(4096, 'x');
        while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
    }

    ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
    ::close(pfd[1]);
    pfd[1] = -1;

    auto restore_stdout_fd = [&] {
        if (saved_stdout >= 0) {
            ::dup2(saved_stdout, STDOUT_FILENO);
            ::close(saved_stdout);
            saved_stdout = -1;
        }
    };
    auto close_pipe_and_restore_stdout = [&] {
        if (pfd[0] >= 0) {
            ::close(pfd[0]);
            pfd[0] = -1;
        }
        std::this_thread::sleep_for(20ms);
        restore_stdout_fd();
    };
    struct ScopeGuard {
        std::function<void()> cleanup;
        ~ScopeGuard() {
            if (cleanup) cleanup();
        }
    } fd_guard{close_pipe_and_restore_stdout};

    bool reopened = false;
    bool ack2_ok = false;
    bool write2_ok = false;
    bool ping_ok = false;
    bool deadline_honored = false;
    std::size_t pending_during_stall = 0;
    int exit_code = -1;
    std::string drained_stdout;
    std::atomic<bool> stop_fill{false};
    std::atomic<std::size_t> filled{0};
    std::thread fill_thread;

    {
        diag::StdoutLogScope logging{wr::running};
        // Park entry #0 so StdoutLog's writer thread blocks in ::write(STDOUT_FILENO).
        ASSERT_FALSE(logging.log.submit("{\"event\":\"stall_anchor\"}"));

        RuntimeFixture f;
        f.gate->block_first_write = true;
        f.gate->fail_first_write = true;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 3000ms));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(phone->wait_audio_ack(-7));
        ASSERT_TRUE(f.gate->wait_entered(1));

        // Completely fill StdoutLog's lossless queue while stdout remains stalled.
        fill_thread = std::thread([&] {
            const std::string filler(200, 's');
            while (!stop_fill.load() && wr::running.load()) {
                if (logging.log.submit(filler)) break;
                ++filled;
            }
        });
        std::size_t stable = filled.load();
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(10ms);
            const std::size_t now = filled.load();
            if (now > 0 && now == stable) break;
            stable = now;
        }

        // Trigger sink write failure -> sink reopen while stdout is 100% stalled.
        f.gate->release();
        const auto reopen_deadline = Clock::now() + 1500ms;
        while (Clock::now() < reopen_deadline) {
            {
                std::lock_guard lock(f.gate->mutex);
                if (f.gate->sinks_opened >= 2U) {
                    reopened = true;
                    break;
                }
            }
            std::this_thread::sleep_for(5ms);
        }

        // Admission, ACK, and session ingress must resume immediately while stdout is stalled.
        if (reopened && phone->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms()))) {
            ack2_ok = phone->wait_audio_ack(-7, 1000ms).has_value();
        }
        {
            std::unique_lock lock(f.gate->mutex);
            write2_ok = f.gate->cv.wait_for(
                lock, 1000ms, [&] { return f.gate->writes_completed >= 1U; });
        }
        if (phone->send_msg(0, proto::encode(proto::PingRequest{42, false, {}}).value())) {
            const auto ping_deadline = Clock::now() + 1000ms;
            while (Clock::now() < ping_deadline) {
                auto msg = phone->recv_msg(250ms);
                if (!msg) break;
                if (msg.value().channel == 0U && proto::decode_ping_response(msg.value().payload)) {
                    ping_ok = true;
                    break;
                }
            }
        }
        pending_during_stall = logging.log.pending_lossless();

        // Runtime must exit cleanly at its own deadline despite stalled stdout.
        std::promise<int> exit_promise;
        auto exit_future = exit_promise.get_future();
        std::thread waiter([&] { exit_promise.set_value(f.join_runtime()); });
        if (exit_future.wait_for(5500ms) == std::future_status::ready) {
            exit_code = exit_future.get();
            deadline_honored = true;
            waiter.join();
            phone->close();
            stop_fill.store(true);
            std::thread reader([&] {
                char buf[4096];
                for (;;) {
                    const ssize_t n = ::read(pfd[0], buf, sizeof(buf));
                    if (n > 0) {
                        drained_stdout.append(buf, static_cast<std::size_t>(n));
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else {
                        break;
                    }
                }
            });
            if (fill_thread.joinable()) fill_thread.join();
            (void)logging.log.finish(2500ms);
            restore_stdout_fd();
            reader.join();
            ::close(pfd[0]);
            pfd[0] = -1;
        } else {
            wr::running.store(false);
            stop_fill.store(true);
            close_pipe_and_restore_stdout();
            waiter.join();
            phone->close();
            if (fill_thread.joinable()) fill_thread.join();
            (void)logging.log.finish(200ms);
        }
    }

    EXPECT_TRUE(reopened);
    EXPECT_GE(pending_during_stall, 1U);
    EXPECT_TRUE(ack2_ok) << "Post-reopen ACK stalled while stdout was full";
    EXPECT_TRUE(write2_ok) << "Post-reopen PCM render stalled while stdout was full";
    EXPECT_TRUE(ping_ok) << "Session ingress stalled while stdout was full";
    EXPECT_TRUE(deadline_honored) << "Wireless runtime missed its deadline while stdout was stalled";
    EXPECT_EQ(exit_code, 0);
    EXPECT_NE(drained_stdout.find("\"event\":\"audio_sink_selected\",\"origin\":\"reopen\""),
              std::string::npos);
}

TEST(WirelessAudioRuntime, FatalWorkerFailureTeardownBoundedWithFullStalledStdout) {
    wr::running.store(true);
    int pfd[2]{-1, -1};
    ASSERT_EQ(::pipe(pfd), 0);
    const int saved_stdout = ::dup(STDOUT_FILENO);
    ASSERT_GE(saved_stdout, 0);

    {
        const int flags = ::fcntl(pfd[1], F_GETFL);
        ASSERT_GE(flags, 0);
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
        std::vector<char> fill(4096, 'x');
        while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
    }

    ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
    ::close(pfd[1]);
    pfd[1] = -1;

    auto close_pipe_and_restore_stdout = [&] {
        if (pfd[0] >= 0) {
            ::close(pfd[0]);
            pfd[0] = -1;
        }
        std::this_thread::sleep_for(20ms);
        ::dup2(saved_stdout, STDOUT_FILENO);
        ::close(saved_stdout);
    };

    std::future_status wait_status = std::future_status::timeout;
    int exit_code = -1;
    bool rt_failed = false;
    bool rt_stopping = false;
    bool running_after = true;
    std::chrono::milliseconds elapsed{9999};

    {
        TempDir unit_dir;
        aa::trust::ApprovedPhoneStore trust{unit_dir.path / "approved-phones.json"};
        wiredtest::CaptureSink dcapture;
        aa::diagnostics::Diagnostics diags{dcapture};
        ASSERT_TRUE(trust.load());
        const aa::trust::TransportIdentity wid{
            aa::trust::WirelessIdentity{"12:34:56:78:9A:BC", "12:34:56:78:9A:BD"}};
        ASSERT_TRUE(trust.approve(wid));

        const char* dbus_addr = std::getenv("DBUS_SESSION_BUS_ADDRESS");
        ASSERT_NE(dbus_addr, nullptr);
        auto helper = helper::BusClient::private_bus_for_test(dbus_addr, trust);
        ASSERT_TRUE(helper);

        ss::SteadyClock sclock;
        aa::trust::SteadyClock tclock;
        aa::trust::PairingPolicy phones{trust, tclock};
        ipc::RandomPairingIdSource ids;

        auto gate = std::make_shared<SinkGate>();
        audio::AudioRenderWorker bad_worker{
            wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
            make_gated_router(gate)};
        ASSERT_TRUE(bad_worker.ready());
        wr::Media bad_media{bad_worker};
        app::WirelessReceiver wrx{{trust, sclock, diags}, *helper.value(), bad_media.config()};
        auto bus = ipc::ControlBusService::start({ipc::current_uid()},
                                                 {ids, phones, &wrx.confirmation()});
        ASSERT_TRUE(bus);
        auto vserv = ipc::VideoServer::listen(
            ipc::VideoSocketPath{(unit_dir.path / "v.sock").string()},
            ipc::VideoServerOptions{{}, ipc::current_uid()});
        ASSERT_TRUE(vserv);
        auto iserv = ipc::InputServer::listen(
            ipc::InputSocketPath{(unit_dir.path / "i.sock").string()},
            ipc::InputServerOptions{ipc::current_uid()});
        ASSERT_TRUE(iserv);

        diag::StdoutLogScope logging{wr::running};
        {
            const std::string line(200, 'f');
            for (std::size_t i = 0; i < diag::StdoutLog::entry_capacity; ++i) {
                if (logging.log.submit(line)) break;
            }
        }

        // Pre-latch worker failure, then run real Runtime::run() with running==true, a 20s deadline,
        // and a full stalled stdout queue. service_audio_failure() must clear running BEFORE log_line().
        const auto role = proto::ChannelRole::media_audio;
        bad_worker.invalidate(role, 55);
        ASSERT_TRUE(bad_worker.submit({{role, 55, {-1LL}}, wiredtest::pcm_unit()}, {role, 55, 55, 1}));
        ASSERT_TRUE(bad_worker.wait_idle(Clock::now() + 2s));
        ASSERT_TRUE(bad_worker.failure());

        wr::Runtime rt{wrx, *helper.value(), bus.value(), vserv.value(), iserv.value(),
                       bad_media, wid, Clock::now() + 20s, std::nullopt, {}, std::nullopt};
        std::promise<int> done_promise;
        auto done_future = done_promise.get_future();
        const auto t0 = Clock::now();
        std::thread runner([&] { done_promise.set_value(rt.run()); });
        wait_status = done_future.wait_for(std::chrono::milliseconds{4500});
        elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
        if (wait_status == std::future_status::ready) {
            exit_code = done_future.get();
            rt_failed = rt.failed;
            rt_stopping = rt.stopping;
            running_after = wr::running.load();
            runner.join();
        } else {
            wr::running.store(false);
            close_pipe_and_restore_stdout();
            runner.join();
        }
        logging.log.finish(std::chrono::milliseconds{200});
        bus.value().close();
    }

    if (pfd[0] >= 0) {
        close_pipe_and_restore_stdout();
    }
    EXPECT_EQ(wait_status, std::future_status::ready)
        << "Runtime::run() blocked on full stalled stdout during fatal worker shutdown";
    EXPECT_EQ(exit_code, 1);
    EXPECT_TRUE(rt_failed);
    EXPECT_TRUE(rt_stopping);
    EXPECT_FALSE(running_after);
    EXPECT_LT(elapsed.count(), 4500);
}

TEST(WirelessAudioRuntime, CompletionServiceFailureTeardownBoundedWithFullStalledStdout) {
    wr::running.store(true);
    int pfd[2]{-1, -1};
    ASSERT_EQ(::pipe(pfd), 0);
    int saved_stdout = ::dup(STDOUT_FILENO);
    ASSERT_GE(saved_stdout, 0);

    {
        const int flags = ::fcntl(pfd[1], F_GETFL);
        ASSERT_GE(flags, 0);
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
        std::vector<char> fill(4096, 'x');
        while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
    }

    ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
    ::close(pfd[1]);
    pfd[1] = -1;

    auto close_pipe_and_restore_stdout = [&] {
        if (pfd[0] >= 0) {
            ::close(pfd[0]);
            pfd[0] = -1;
        }
        std::this_thread::sleep_for(20ms);
        if (saved_stdout >= 0) {
            ::dup2(saved_stdout, STDOUT_FILENO);
            ::close(saved_stdout);
            saved_stdout = -1;
        }
    };
    struct ScopeGuard {
        std::function<void()> cleanup;
        ~ScopeGuard() {
            if (cleanup) cleanup();
        }
    } fd_guard{close_pipe_and_restore_stdout};

    std::future_status wait_status = std::future_status::timeout;
    int exit_code = -1;
    std::atomic<bool> hook_triggered{false};
    std::atomic<bool> armed{false};
    bool rt_failed = false;
    bool rt_stopping = false;
    bool running_after = true;
    std::atomic<bool> queue_filled{false};
    std::atomic<bool> stop_fill{false};
    std::atomic<std::size_t> filled{0};
    std::thread fill_thread;

    {
        diag::StdoutLogScope logging{wr::running};
        ASSERT_FALSE(logging.log.submit("{\"event\":\"stall_anchor\"}"));

        RuntimeFixture f;
        auto on_before = [&](app::WiredSession&, bool) {
            if (!queue_filled.load()) return;
            bool expected = false;
            if (armed.compare_exchange_strong(expected, true)) {
                hook_triggered.store(true);
                const auto role = proto::ChannelRole::guidance_audio;
                f.audio_worker->invalidate(role, 77);
                (void)f.audio_worker->submit({{role, 77, {-1LL}}, wiredtest::pcm_unit()},
                                             {role, 77, 77, 1});
                (void)f.audio_worker->wait_idle(Clock::now() + 2s);
            }
        };
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s, on_before));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        fill_thread = std::thread([&] {
            const std::string filler(200, 'c');
            while (!stop_fill.load() && wr::running.load()) {
                if (logging.log.submit(filler)) break;
                ++filled;
            }
        });
        std::size_t stable = filled.load();
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(10ms);
            const std::size_t now = filled.load();
            if (now > 0 && now == stable) break;
            stable = now;
        }
        queue_filled.store(true);

        // Trigger completion pump with full stalled stdout: failure latches AFTER Runtime's initial
        // service_audio_failure() check and right before app::service_audio_completions() runs.
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));

        std::promise<int> done_promise;
        auto done_future = done_promise.get_future();
        std::thread waiter([&] { done_promise.set_value(f.join_runtime()); });
        wait_status = done_future.wait_for(std::chrono::milliseconds{4500});
        if (wait_status == std::future_status::ready) {
            exit_code = done_future.get();
            rt_failed = f.runtime->failed;
            rt_stopping = f.runtime->stopping;
            running_after = wr::running.load();
            waiter.join();
        } else {
            wr::running.store(false);
            stop_fill.store(true);
            close_pipe_and_restore_stdout();
            waiter.join();
        }
        phone->close();
        stop_fill.store(true);
        if (fill_thread.joinable()) fill_thread.join();
        logging.log.finish(std::chrono::milliseconds{200});
    }

    EXPECT_TRUE(hook_triggered.load());
    EXPECT_EQ(wait_status, std::future_status::ready)
        << "Completion pump called session.fail() and blocked on full stalled stdout";
    EXPECT_EQ(exit_code, 1);
    EXPECT_TRUE(rt_failed);
    EXPECT_TRUE(rt_stopping);
    EXPECT_FALSE(running_after);
}

TEST(WirelessAudioRuntime, RuntimeAvPendingDuplicateBeforeAckEmitsQueueRejectionAndCreditTrace) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    {
        RuntimeFixture f;
        f.drift_rules = true; // a withheld credit (see RuntimeFixture::drift_rules)
        f.gate->block_first_write = true;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(phone->wait_audio_ack(-7));
        ASSERT_TRUE(f.gate->wait_entered(1));

        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(phone->wait_audio_ack(-7));

        // Chunk 3 holds AvSink::pending_ while reservation credit is deferred;
        // Chunk 4 hits av_pending and emits poll_error_json with av_credit_trace.
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'100'000'000ULL, pcm_50ms())));
        {
            std::unique_lock lock(f.gate->mutex);
            (void)f.gate->cv.wait_for(lock, 40ms, [] { return false; });
        }
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'150'000'000ULL, pcm_50ms())));

        // Wait for Runtime to retire link 1 and open listener 2.
        ASSERT_TRUE(f.backend->wait_authorized(2));
        f.gate->release();
        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("av_pending", output);

    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_NE(output.find("\"event\":\"err\",\"detail\":\"poll\",\"code\":\"ipc_queue_full\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"queue_rejection\":{\"source\":\"av_pending\""),
              std::string::npos) << output;
    EXPECT_NE(output.find("\"av_credit_trace\":{"), std::string::npos) << output;
}

TEST(WirelessAudioRuntime, UnregisteredChannelPollErrorEmitsRejectedFrameFields) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    {
        RuntimeFixture f;
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        // Send an encrypted frame for unregistered channel 120 with message id 0x8005 (32773).
        ASSERT_TRUE(phone->send_msg(120, {std::byte{0x80}, std::byte{0x05}, std::byte{0x00}}));

        ASSERT_TRUE(f.backend->wait_authorized(2));
        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("unregistered_channel", output);

    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_NE(output.find("\"event\":\"err\",\"detail\":\"poll\",\"code\":\"channel_not_registered\","
                          "\"reject_channel\":120,\"reject_msg_id\":32773"),
              std::string::npos) << output;
}

TEST(WirelessAudioRuntime, SynchronousAudioSinkBaselineVsRenderWorkerBehavior) {
    // 1. Synchronous AudioSink baseline blocks poll_transport() while sink->write() holds.
    {
        auto gate = std::make_shared<SinkGate>();
        gate->block_first_write = true;
        auto router = audio::detail::open_router_with_sink_for_test(
            wr::audio_config(audio::SinkBackend::pulse), std::make_unique<GatedSink>(gate));
        ASSERT_TRUE(router);
        SyncRouterAudioSink baseline_sink{router.value()};

        ss::test::MapTrustStore trust;
        ss::test::ManualClock clock;
        wiredtest::CaptureSink dcapture;
        aa::diagnostics::Diagnostics diagnostics{dcapture};
        wiredtest::ScriptedTransport transport;
        app::WiredSession session{{trust, clock, diagnostics}};

        const aa::trust::PhoneIdentity phone{"baseline-phone"};
        trust.set(phone, aa::trust::Decision::approved);
        ASSERT_TRUE(session.configure({
            {proto::ServiceKey{99}, proto::ChannelRole::video,
             proto::VideoConfiguration{{{800, 480, 30}}}},
            {proto::ServiceKey{100}, proto::ChannelRole::media_audio,
             proto::AudioConfiguration{{{48000, 16, 2}}}},
        }));
        EXPECT_TRUE(session.register_av_sink(proto::ChannelRole::media_audio, baseline_sink));

        session.attach_transport(&transport);
        auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
        auto* cipher = owned.get();
        session.attach_cipher(std::move(owned));
        ASSERT_TRUE(session.apply(ss::Event::start_discovery));
        ASSERT_TRUE(session.phone_discovered(phone));
        ASSERT_TRUE(session.apply(ss::Event::transport_ready));
        wiredtest::walk_auth(session, transport);
        ASSERT_TRUE(session.announce_services());
        for (const std::int32_t s : {99, 100}) {
            transport.push_inbound(wiredtest::open_request_frame(s));
            ASSERT_TRUE(session.poll_transport());
        }
        ASSERT_TRUE(session.apply(ss::Event::negotiation_succeeded));

        auto push_enc = [&](std::uint8_t ch, std::vector<std::byte> payload) {
            auto frames = tr::encode_message(
                {ch, tr::MessageKind::specific, std::move(payload)},
                tr::Encryption::encrypted, cipher);
            ASSERT_TRUE(frames);
            for (auto& fr : frames.value()) transport.push_inbound(std::move(fr));
        };
        push_enc(100, proto::encode(proto::AvSinkSetup{}).value());
        ASSERT_TRUE(session.poll_transport());
        push_enc(100, proto::encode(proto::AvSinkStart{-7, 0}).value());
        ASSERT_TRUE(session.poll_transport());
        push_enc(100, av_data_msg(1'000'000'000ULL, pcm_50ms()));

        std::atomic<bool> poll_finished{false};
        std::thread poller([&] {
            EXPECT_TRUE(session.poll_transport());
            poll_finished.store(true);
        });
        ASSERT_TRUE(gate->wait_entered(1));
        std::this_thread::sleep_for(60ms);
        EXPECT_FALSE(poll_finished.load());
        gate->release();
        poller.join();
        EXPECT_TRUE(poll_finished.load());
    }

    // 2. AudioRenderWorker path returns poll_transport() immediately while sink->write() holds.
    {
        auto gate = std::make_shared<SinkGate>();
        gate->block_first_write = true;
        audio::AudioRenderWorker worker{
            wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
            make_gated_router(gate)};
        ASSERT_TRUE(worker.ready());

        ss::test::MapTrustStore trust;
        ss::test::ManualClock clock;
        wiredtest::CaptureSink dcapture;
        aa::diagnostics::Diagnostics diagnostics{dcapture};
        wiredtest::ScriptedTransport transport;
        app::WiredSession session{{trust, clock, diagnostics}};

        const aa::trust::PhoneIdentity phone{"worker-phone"};
        trust.set(phone, aa::trust::Decision::approved);
        wr::Media media{worker};
        ASSERT_TRUE(session.configure(media.config().services));
        auto video_pair = videotest::make_pair(ipc::NegotiatedLimits{});
        ASSERT_TRUE(video_pair);
        media.video.install(std::move(video_pair.value().producer));
        ASSERT_TRUE(media.bind(session));

        session.attach_transport(&transport);
        auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
        auto* cipher = owned.get();
        session.attach_cipher(std::move(owned));
        ASSERT_TRUE(session.apply(ss::Event::start_discovery));
        ASSERT_TRUE(session.phone_discovered(phone));
        ASSERT_TRUE(session.apply(ss::Event::transport_ready));
        wiredtest::walk_auth(session, transport);
        ASSERT_TRUE(session.announce_services());
        for (const std::int32_t s : {99, 100, 101, 102, 104}) {
            transport.push_inbound(wiredtest::open_request_frame(s));
            ASSERT_TRUE(session.poll_transport());
        }
        ASSERT_TRUE(session.apply(ss::Event::negotiation_succeeded));

        auto push_enc = [&](std::uint8_t ch, std::vector<std::byte> payload) {
            auto frames = tr::encode_message(
                {ch, tr::MessageKind::specific, std::move(payload)},
                tr::Encryption::encrypted, cipher);
            ASSERT_TRUE(frames);
            for (auto& fr : frames.value()) transport.push_inbound(std::move(fr));
        };
        push_enc(99, proto::encode(proto::AvSinkSetup{proto::AvSinkCodec::h264}).value());
        ASSERT_TRUE(session.poll_transport());
        push_enc(99, proto::encode(proto::AvSinkStart{1, 0}).value());
        ASSERT_TRUE(session.poll_transport());
        push_enc(100, proto::encode(proto::AvSinkSetup{}).value());
        ASSERT_TRUE(session.poll_transport());
        push_enc(100, proto::encode(proto::AvSinkStart{-7, 0}).value());
        ASSERT_TRUE(session.poll_transport());
        push_enc(100, av_data_msg(1'000'000'000ULL, pcm_50ms()));

        const auto t0 = Clock::now();
        ASSERT_TRUE(session.poll_transport());
        EXPECT_LT(Clock::now() - t0, 50ms);
        ASSERT_TRUE(gate->wait_entered(1));

        // Control ping and video IDR complete immediately while audio sink write remains blocked.
        const std::size_t sent_before = transport.sent_count();
        push_enc(0, proto::encode(proto::PingRequest{77, false, {}}).value());
        ASSERT_TRUE(session.poll_transport());
        EXPECT_GT(transport.sent_count(), sent_before);

        push_enc(99, av_data_msg(1'050'000'000ULL, wiredtest::kVideoIdr));
        ASSERT_TRUE(session.poll_transport());
        const auto v = video_pair.value().consumer.receive(aa::core::Milliseconds{500});
        ASSERT_TRUE(v);
        EXPECT_EQ(v.value(), ipc::ReceiveStatus::complete);

        gate->release();
        ASSERT_TRUE(worker.wait_idle(Clock::now() + 2s));
        worker.stop();
        EXPECT_TRUE(worker.finish());
    }
}

TEST(WirelessAudioRuntime, AckDequeuedBeforeReopenIsHeldUntilReopenCompletes) {
    // 1. Deterministic wire-level check: service_audio_completions() dequeues chunk 2 just
    //    before SinkState::reopening is set, then holds the ACK until reopen finishes.
    {
        auto gate = std::make_shared<SinkGate>();
        gate->block_first_write = true;
        gate->fail_first_write = true;
        std::mutex reopen_mutex;
        std::condition_variable reopen_cv;
        std::size_t open_calls = 0;
        bool reopen_entered = false;
        bool release_reopen = false;
        struct ReopenGuard {
            std::mutex& m;
            std::condition_variable& cv;
            bool& release;
            ~ReopenGuard() {
                std::lock_guard lock(m);
                release = true;
                cv.notify_all();
            }
        } reopen_guard{reopen_mutex, reopen_cv, release_reopen};

        audio::AudioRenderWorker worker{
            wr::audio_config(audio::SinkBackend::pulse), wr::audio_telemetry(),
            [&](const audio::RouterConfig& config) {
                bool is_reopen = false;
                {
                    std::lock_guard lock(reopen_mutex);
                    ++open_calls;
                    is_reopen = open_calls >= 2U;
                    if (is_reopen) {
                        reopen_entered = true;
                        reopen_cv.notify_all();
                    }
                }
                if (is_reopen) {
                    std::unique_lock lock(reopen_mutex);
                    (void)reopen_cv.wait_for(lock, 5s, [&] { return release_reopen; });
                }
                return make_gated_router(gate)(config);
            }};
        ASSERT_TRUE(worker.ready());

        ss::test::MapTrustStore trust;
        ss::test::ManualClock clock;
        wiredtest::CaptureSink dcapture;
        aa::diagnostics::Diagnostics diagnostics{dcapture};
        wiredtest::ScriptedTransport transport;
        app::WiredSession session{{trust, clock, diagnostics}};

        const aa::trust::PhoneIdentity phone{"reopen-ack-phone"};
        trust.set(phone, aa::trust::Decision::approved);
        wr::Media media{worker};
        ASSERT_TRUE(session.configure(media.config().services));
        ASSERT_TRUE(media.bind(session));

        session.attach_transport(&transport);
        auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
        auto* cipher = owned.get();
        session.attach_cipher(std::move(owned));
        ASSERT_TRUE(session.apply(ss::Event::start_discovery));
        ASSERT_TRUE(session.phone_discovered(phone));
        ASSERT_TRUE(session.apply(ss::Event::transport_ready));
        wiredtest::walk_auth(session, transport);
        ASSERT_TRUE(session.announce_services());
        for (const std::int32_t s : {99, 100, 101, 102, 104}) {
            transport.push_inbound(wiredtest::open_request_frame(s));
            ASSERT_TRUE(session.poll_transport());
        }
        ASSERT_TRUE(session.apply(ss::Event::negotiation_succeeded));

        auto push_enc = [&](std::uint8_t ch, std::vector<std::byte> payload) {
            auto frames = tr::encode_message(
                {ch, tr::MessageKind::specific, std::move(payload)},
                tr::Encryption::encrypted, cipher);
            ASSERT_TRUE(frames);
            for (auto& fr : frames.value()) transport.push_inbound(std::move(fr));
        };
        push_enc(100, proto::encode(proto::AvSinkSetup{}).value());
        ASSERT_TRUE(session.poll_transport());
        push_enc(100, proto::encode(proto::AvSinkStart{-7, 0}).value());
        ASSERT_TRUE(session.poll_transport());

        // Chunk 1 blocks inside GatedSink::write() and sends its ACK.
        push_enc(100, av_data_msg(1'000'000'000ULL, pcm_50ms()));
        ASSERT_TRUE(session.poll_transport());
        ASSERT_TRUE(app::service_audio_completions(session, worker, false));
        ASSERT_TRUE(gate->wait_entered(1));
        const std::size_t sent_before_chunk2 = transport.sent_count();

        std::atomic<bool> arm_reopen_on_dequeue{true};
        std::atomic<bool> hook_fired{false};
        worker.on_completion_dequeued_for_test = [&](const aa::channels::AvDeliveryId&) {
            if (!arm_reopen_on_dequeue.exchange(false)) { return; }
            hook_fired.store(true);
            gate->release();
            std::unique_lock lock(reopen_mutex);
            (void)reopen_cv.wait_for(lock, 5s, [&] { return reopen_entered; });
        };

        // Chunk 2 completion is dequeued before reopening, then held while reopen is active.
        push_enc(100, av_data_msg(1'050'000'000ULL, pcm_50ms()));
        ASSERT_TRUE(session.poll_transport());
        ASSERT_TRUE(app::service_audio_completions(session, worker, false));
        EXPECT_TRUE(hook_fired.load());
        EXPECT_EQ(transport.sent_count(), sent_before_chunk2)
            << "ACK dequeued just before reopen must not be sent during reopen";

        // Repeated completion pumping during reopen still must not emit the ACK.
        ASSERT_TRUE(app::service_audio_completions(session, worker, false));
        EXPECT_EQ(transport.sent_count(), sent_before_chunk2);
        EXPECT_TRUE(worker.has_completed_for_test());

        {
            std::lock_guard lock(reopen_mutex);
            release_reopen = true;
            reopen_cv.notify_all();
        }
        const auto ack_deadline = Clock::now() + 2s;
        while (Clock::now() < ack_deadline && transport.sent_count() == sent_before_chunk2) {
            ASSERT_TRUE(app::service_audio_completions(session, worker, false));
            std::this_thread::sleep_for(2ms);
        }
        EXPECT_EQ(transport.sent_count(), sent_before_chunk2 + 1U)
            << "Held ACK must be sent once sink reopen completes";

        worker.stop();
        EXPECT_TRUE(worker.finish());
    }

    // 2. End-to-end Runtime + PhonePeer TCP check across sink reopen.
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    std::mutex reopen_mutex;
    std::condition_variable reopen_cv;
    std::size_t open_calls = 0;
    bool reopen_entered = false;
    bool release_reopen = false;
    bool hook_finished = false;
    std::atomic<bool> arm_reopen_on_dequeue{false};
    std::atomic<bool> hook_fired{false};
    std::atomic<std::size_t> serviced_during_reopen{0};
    struct ReopenGuard {
        std::mutex& m;
        std::condition_variable& cv;
        bool& release;
        ~ReopenGuard() {
            std::lock_guard lock(m);
            release = true;
            cv.notify_all();
        }
    } reopen_guard{reopen_mutex, reopen_cv, release_reopen};

    {
        RuntimeFixture f;
        f.gate->block_first_write = true;
        f.gate->fail_first_write = true;
        f.custom_open = [&](const audio::RouterConfig& config) {
            bool is_reopen = false;
            {
                std::lock_guard lock(reopen_mutex);
                ++open_calls;
                is_reopen = open_calls >= 2U;
                if (is_reopen) {
                    reopen_entered = true;
                    reopen_cv.notify_all();
                }
            }
            if (is_reopen) {
                std::unique_lock lock(reopen_mutex);
                (void)reopen_cv.wait_for(lock, 5s, [&] { return release_reopen; });
            }
            return make_gated_router(f.gate)(config);
        };

        auto on_after = [&](app::WiredSession&, bool, const aa::core::Result<void>&) {
            std::lock_guard lock(reopen_mutex);
            if (reopen_entered && !release_reopen && hook_finished) {
                ++serviced_during_reopen;
            }
        };
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 20s, {}, on_after));
        f.audio_worker->on_completion_dequeued_for_test =
            [&](const aa::channels::AvDeliveryId&) {
                if (!arm_reopen_on_dequeue.exchange(false)) { return; }
                hook_fired.store(true);
                f.gate->release();
                {
                    std::unique_lock lock(reopen_mutex);
                    (void)reopen_cv.wait_for(lock, 5s, [&] { return reopen_entered; });
                    hook_finished = true;
                }
                reopen_cv.notify_all();
            };

        ASSERT_TRUE(f.backend->wait_authorized(1));
        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())));
        ASSERT_TRUE(phone->wait_audio_ack(-7));
        ASSERT_TRUE(f.gate->wait_entered(1));

        arm_reopen_on_dequeue.store(true);
        ASSERT_TRUE(phone->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms())));
        {
            std::unique_lock lock(reopen_mutex);
            ASSERT_TRUE(reopen_cv.wait_for(lock, 5s, [&] {
                return reopen_entered && hook_finished;
            }));
        }
        EXPECT_TRUE(hook_fired.load());

        // Let Runtime execute multiple completion turns while reopen remains held blocked.
        const auto hold_deadline = Clock::now() + 1s;
        while (Clock::now() < hold_deadline && serviced_during_reopen.load() < 3U) {
            std::this_thread::sleep_for(5ms);
        }
        EXPECT_GE(serviced_during_reopen.load(), 3U);
        bool seq2_acked_during_reopen = false;
        {
            const auto snap = f.audio_worker->credit_observation_for_test();
            for (std::size_t i = 0; i < snap.size; ++i) {
                const auto& ev = snap.events[i];
                if (ev.observation.event == aa::channels::AvCreditEvent::ack &&
                    ev.observation.delivery.sequence >= 2U) {
                    seq2_acked_during_reopen = true;
                }
            }
        }
        const bool completed_still_held = f.audio_worker->has_completed_for_test();

        // Finish reopen; held ACK 2 must now arrive on the peer socket, and chunk 3 must render.
        {
            std::lock_guard lock(reopen_mutex);
            release_reopen = true;
            reopen_cv.notify_all();
        }
        const bool ack_sent_after_reopen = phone->wait_audio_ack(-7, 2s).has_value();
        const bool chunk3_sent =
            phone->send_msg(100, av_data_msg(1'100'000'000ULL, pcm_50ms())).has_value();
        const bool chunk3_acked = chunk3_sent && phone->wait_audio_ack(-7, 2s).has_value();
        const bool worker_idle = f.audio_worker->wait_idle(Clock::now() + 2s);
        bool write_completed = false;
        {
            std::unique_lock lock(f.gate->mutex);
            write_completed = f.gate->cv.wait_for(
                lock, 2s, [&] { return f.gate->writes_completed >= 1U; });
        }
        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone->close();
        exit_code = f.stop_and_join();
        output = capture.stop();
        EXPECT_FALSE(seq2_acked_during_reopen)
            << "ACK dequeued just before reopen must not be sent during reopen";
        EXPECT_TRUE(completed_still_held);
        EXPECT_TRUE(ack_sent_after_reopen)
            << "Held ACK must be sent once sink reopen completes";
        EXPECT_TRUE(chunk3_sent);
        EXPECT_TRUE(chunk3_acked);
        EXPECT_TRUE(worker_idle);
        EXPECT_TRUE(write_completed);
    }
    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_GE(open_calls, 2U);
}

struct StalledStdoutProbe final {
    static inline std::mutex mutex;
    static inline std::condition_variable cv;
    static inline bool released{false};
    static inline std::size_t calls{0};
    static inline std::string written;

    static void reset() {
        std::lock_guard lock(mutex);
        released = false;
        calls = 0;
        written.clear();
    }
    static void release() {
        std::lock_guard lock(mutex);
        released = true;
        cv.notify_all();
    }
    static bool wait_entered(std::size_t count) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, 5s, [&] { return calls >= count; });
    }
    static ssize_t write(int, const void* buf, std::size_t len) {
        {
            std::unique_lock lock(mutex);
            ++calls;
            cv.notify_all();
            if (calls == 1U) {
                (void)cv.wait_for(lock, 5s, [&] { return released; });
            }
            written.append(static_cast<const char*>(buf), len);
        }
        return static_cast<ssize_t>(len);
    }
};

TEST(WirelessAudioRuntime, StdoutLogFifoFairPendingLosslessIsNotOvertakenBySmallerRecords) {
    StalledStdoutProbe::reset();
    std::atomic<bool> running{true};
    diag::StdoutLog log{running, &StalledStdoutProbe::write, &diag::StdoutLog::Clock::now,
                        {1e9, 1e9}};

    const std::string anchor = "{\"event\":\"anchor\"}";
    ASSERT_FALSE(log.submit(anchor));
    ASSERT_TRUE(StalledStdoutProbe::wait_entered(1));

    // Fill queue until exactly 100 bytes remain free in byte_capacity.
    const std::size_t anchor_charge = anchor.size() + 1;
    const std::string filler(diag::StdoutLog::byte_capacity - anchor_charge - 100 - 1, 'F');
    ASSERT_FALSE(log.submit(filler));

    // A 300-byte non-blocking lossless record exceeds the 100 free bytes and parks.
    const std::string parked_300(300, 'P');
    ASSERT_FALSE(log.submit_pending(parked_300));
    EXPECT_EQ(log.pending_lossless(), 1U);

    // Smaller media telemetry (21 bytes) would fit the 100 free bytes, but must drop cleanly
    // instead of overtaking the parked lossless record.
    const std::string small_media(20, 'M');
    ASSERT_FALSE(log.submit_media("audio_write_completed", small_media));
    EXPECT_EQ(log.media_drops().backpressure, 1U);

    // A smaller lossless submit (29 bytes) must also wait behind the parked head.
    const std::string small_lossless = "{\"event\":\"after_park\"}";
    std::promise<std::error_code> small_promise;
    auto small_future = small_promise.get_future();
    std::thread small_submitter([&] { small_promise.set_value(log.submit(small_lossless)); });
    EXPECT_EQ(small_future.wait_for(80ms), std::future_status::timeout)
        << "Smaller lossless record overtook parked pending_lossless head";

    StalledStdoutProbe::release();
    ASSERT_EQ(small_future.wait_for(5s), std::future_status::ready);
    small_submitter.join();
    EXPECT_FALSE(small_future.get());
    EXPECT_FALSE(log.finish());

    std::string output;
    {
        std::lock_guard lock(StalledStdoutProbe::mutex);
        output = StalledStdoutProbe::written;
    }
    const auto parked_pos = output.find(parked_300);
    const auto small_pos = output.find(small_lossless);
    ASSERT_NE(parked_pos, std::string::npos);
    ASSERT_NE(small_pos, std::string::npos);
    EXPECT_LT(parked_pos, small_pos);
    EXPECT_EQ(output.find(small_media), std::string::npos);
}

TEST(WirelessAudioRuntime, ParkedPendingOverflowEnobufsLatchesErrorThroughLaterDrain) {
    wr::running.store(true);
    int pfd[2]{-1, -1};
    ASSERT_EQ(::pipe(pfd), 0);
    int saved_stdout = ::dup(STDOUT_FILENO);
    ASSERT_GE(saved_stdout, 0);

    {
        const int flags = ::fcntl(pfd[1], F_GETFL);
        ASSERT_GE(flags, 0);
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
        std::vector<char> fill(4096, 'x');
        while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
        ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
    }

    ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
    ::close(pfd[1]);
    pfd[1] = -1;

    auto restore_stdout_fd = [&] {
        if (saved_stdout >= 0) {
            ::dup2(saved_stdout, STDOUT_FILENO);
            ::close(saved_stdout);
            saved_stdout = -1;
        }
    };
    auto close_pipe_and_restore_stdout = [&] {
        if (pfd[0] >= 0) {
            ::close(pfd[0]);
            pfd[0] = -1;
        }
        std::this_thread::sleep_for(20ms);
        restore_stdout_fd();
    };
    struct ScopeGuard {
        std::function<void()> cleanup;
        ~ScopeGuard() {
            if (cleanup) cleanup();
        }
    } fd_guard{close_pipe_and_restore_stdout};

    int exit_code = -1;
    bool authorized = false;
    bool rt_failed = false;
    std::size_t pending_before_overflow = 0;
    bool running_before_overflow = false;
    bool running_after_overflow = true;
    std::error_code finish_error;
    std::error_code latched_during_stall;
    std::error_code latched_after_drain;
    std::uint64_t shutdown_drops = 999;
    std::string drained_stdout;

    {
        diag::StdoutLogScope logging{wr::running};
        const bool anchor_ok = !logging.log.submit("{\"event\":\"stall_anchor\"}");

        RuntimeFixture f;
        f.start(Clock::now() + 10s);
        authorized = anchor_ok && f.backend && f.backend->wait_authorized(1);

        if (authorized) {
            // Leave < 200 bytes free in byte_capacity without blocking submit().
            const std::string bulk(diag::StdoutLog::byte_capacity - 4096, 'q');
            (void)logging.log.submit(bulk);
            const std::string pad(255, 'p');
            for (int i = 0; i < 15; ++i) {
                (void)logging.log.submit(pad);
            }
            for (std::size_t i = 0; i < diag::StdoutLog::pending_lossless_capacity; ++i) {
                wr::log_line_nonblocking("{\"event\":\"parked\",\"seq\":" + std::to_string(i) +
                                         ",\"pad\":\"" + std::string(180, 'x') + "\"}");
            }
            pending_before_overflow = logging.log.pending_lossless();
            running_before_overflow = wr::running.load();

            // 257th record overflows pending_lossless with ENOBUFS, latching error and stopping runtime.
            wr::log_line_nonblocking("{\"event\":\"overflow_257\",\"pad\":\"" +
                                     std::string(180, 'y') + "\"}");
            running_after_overflow = wr::running.load();
            latched_during_stall = logging.log.latched_error();
        } else {
            wr::running.store(false);
        }

        // Now stdout recovers and drains every queued/parked record cleanly.
        std::thread reader([&] {
            char buf[4096];
            for (;;) {
                const ssize_t n = ::read(pfd[0], buf, sizeof(buf));
                if (n > 0) {
                    drained_stdout.append(buf, static_cast<std::size_t>(n));
                } else if (n < 0 && errno == EINTR) {
                    continue;
                } else {
                    break;
                }
            }
        });

        exit_code = f.join_runtime();
        rt_failed = f.runtime ? f.runtime->failed : false;
        finish_error = logging.log.finish(2500ms);
        latched_after_drain = logging.log.latched_error();
        shutdown_drops = logging.log.shutdown_drops();
        restore_stdout_fd();
        reader.join();
        ::close(pfd[0]);
        pfd[0] = -1;
    }

    ASSERT_TRUE(authorized);
    EXPECT_EQ(pending_before_overflow, diag::StdoutLog::pending_lossless_capacity);
    EXPECT_TRUE(running_before_overflow);
    EXPECT_FALSE(running_after_overflow);
    EXPECT_EQ(latched_during_stall.value(), ENOBUFS);
    EXPECT_EQ(latched_after_drain.value(), ENOBUFS);
    EXPECT_EQ(finish_error.value(), ENOBUFS);
    EXPECT_EQ(shutdown_drops, 0U);
    EXPECT_TRUE(rt_failed);
    EXPECT_EQ(exit_code, 1);
    EXPECT_NE(drained_stdout.find("\"event\":\"parked\",\"seq\":255"), std::string::npos);
    EXPECT_EQ(drained_stdout.find("\"event\":\"overflow_257\""), std::string::npos);
}

TEST(WirelessAudioRuntime, ReopenWithInFlightAckAndStalledStdoutCompletesOrFailsBounded) {
    static_assert(audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout >
                  aa::core::kDefaultSendBudget);
    // 1. Checkpoint watchdog triggers during an in-flight ACK send while stdout is fully stalled
    //    and a sink reopen starts: checkpoint logging must not block and reopen must complete.
    {
        wr::running.store(true);
        int pfd[2]{-1, -1};
        ASSERT_EQ(::pipe(pfd), 0);
        int saved_stdout = ::dup(STDOUT_FILENO);
        ASSERT_GE(saved_stdout, 0);

        {
            const int flags = ::fcntl(pfd[1], F_GETFL);
            ASSERT_GE(flags, 0);
            ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
            std::vector<char> fill(4096, 'x');
            while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
            ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
        }

        ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
        ::close(pfd[1]);
        pfd[1] = -1;

        auto close_pipe_and_restore_stdout = [&] {
            if (pfd[0] >= 0) {
                ::close(pfd[0]);
                pfd[0] = -1;
            }
            std::this_thread::sleep_for(20ms);
            if (saved_stdout >= 0) {
                ::dup2(saved_stdout, STDOUT_FILENO);
                ::close(saved_stdout);
                saved_stdout = -1;
            }
        };
        struct ScopeGuard {
            std::function<void()> cleanup;
            ~ScopeGuard() {
                if (cleanup) cleanup();
            }
        } fd_guard{close_pipe_and_restore_stdout};

        bool anchor_stalled = false;
        bool started_ok = false;
        bool auth_ok = false;
        bool connected_ok = false;
        bool handshake_ok = false;
        bool session_active_ok = false;
        bool send1_ok = false;
        bool entered1_ok = false;
        bool reopened = false;
        bool ack1_ok = false;
        bool deadline_honored = false;
        int exit_code = -1;
        std::uint64_t media_backpressure_drops = 0;
        std::atomic<bool> stop_fill{false};
        std::atomic<bool> arm_watchdog_on_ack1{false};
        std::atomic<bool> watchdog_armed{false};
        std::atomic<std::size_t> filled{0};
        std::thread fill_thread;

        {
            diag::StdoutLogScope logging{wr::running};
            anchor_stalled = !logging.log.submit("{\"event\":\"stall_anchor\"}");

            RuntimeFixture f;
            f.gate->block_first_write = true;
            f.gate->fail_first_write = true;
            auto on_before = [&](app::WiredSession&, bool) {
                if (!arm_watchdog_on_ack1.load() || !f.audio_worker->has_completed_for_test()) {
                    return;
                }
                if (arm_watchdog_on_ack1.exchange(false)) {
                    // Pre-arm watchdog 6s in the past so the very next Runtime::checkpoint()
                    // inside complete_av_delivery()'s TcpIo::wait() fires while ack_sending_ > 0.
                    f.runtime->selection_watchdog.reset();
                    (void)f.runtime->selection_watchdog.check(
                        true, false, Clock::now() - std::chrono::seconds{6});
                    watchdog_armed.store(true);
                }
            };
            f.start(Clock::now() + 4000ms, on_before);
            started_ok = f.runtime != nullptr && !::testing::Test::HasFatalFailure();
            auth_ok = started_ok && f.backend && f.backend->wait_authorized(1);

            std::unique_ptr<PhonePeer> phone;
            if (auth_ok) {
                auto phone_res = PhonePeer::connect(f.port);
                connected_ok = phone_res.has_value();
                if (phone_res) {
                    phone = std::move(phone_res).value();
                    phone->handshake_and_open_av(-7, /*start_video=*/false);
                    handshake_ok = !::testing::Test::HasFatalFailure();
                    if (handshake_ok) {
                        const auto active_deadline = Clock::now() + 2000ms;
                        std::int64_t ping_ts = 100;
                        while (Clock::now() < active_deadline && !f.wait_session_active(20ms)) {
                            const auto enc = proto::encode(proto::PingRequest{++ping_ts, false, {}});
                            if (!enc || !phone->send_msg(0, enc.value())) break;
                            (void)phone->recv_msg(250ms);
                        }
                        session_active_ok = f.wait_session_active(100ms);
                    }
                }
            }

            if (session_active_ok) {
                // Completely fill StdoutLog's lossless queue while stdout remains stalled.
                fill_thread = std::thread([&] {
                    const std::string filler(200, 'w');
                    while (!stop_fill.load() && wr::running.load()) {
                        if (logging.log.submit(filler)) break;
                        ++filled;
                    }
                });
                std::size_t stable = filled.load();
                for (int i = 0; i < 40; ++i) {
                    std::this_thread::sleep_for(10ms);
                    const std::size_t now = filled.load();
                    if (now > 0 && now == stable) break;
                    stable = now;
                }

                // Send chunk 1 (whose ACK will fire the watchdog inside checkpoint),
                // wait until it enters the sink and arms the watchdog, then fail write 1 to reopen.
                arm_watchdog_on_ack1.store(true);
                send1_ok = phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())).has_value();
                entered1_ok = send1_ok && f.gate->wait_entered(1, 2000ms);
                const auto arm_deadline = Clock::now() + 1000ms;
                while (entered1_ok && !watchdog_armed.load() && Clock::now() < arm_deadline) {
                    std::this_thread::sleep_for(2ms);
                }
                f.gate->release();

                const auto reopen_deadline = Clock::now() + 1500ms;
                while (entered1_ok && Clock::now() < reopen_deadline) {
                    {
                        std::lock_guard lock(f.gate->mutex);
                        if (f.gate->sinks_opened >= 2U) {
                            reopened = true;
                            break;
                        }
                    }
                    std::this_thread::sleep_for(5ms);
                }
                if (reopened) {
                    ack1_ok = phone->wait_audio_ack(-7, 1000ms).has_value();
                }
                media_backpressure_drops = logging.log.media_drops().backpressure;
            }

            if (started_ok) {
                std::promise<int> exit_promise;
                auto exit_future = exit_promise.get_future();
                std::thread waiter([&] { exit_promise.set_value(f.join_runtime()); });
                if (exit_future.wait_for(7000ms) == std::future_status::ready) {
                    exit_code = exit_future.get();
                    deadline_honored = true;
                    waiter.join();
                    if (phone) phone->close();
                    stop_fill.store(true);
                    close_pipe_and_restore_stdout();
                    if (fill_thread.joinable()) fill_thread.join();
                    (void)logging.log.finish(200ms);
                } else {
                    wr::running.store(false);
                    stop_fill.store(true);
                    close_pipe_and_restore_stdout();
                    waiter.join();
                    if (phone) phone->close();
                    if (fill_thread.joinable()) fill_thread.join();
                    (void)logging.log.finish(200ms);
                }
            } else {
                wr::running.store(false);
                stop_fill.store(true);
                close_pipe_and_restore_stdout();
                if (fill_thread.joinable()) fill_thread.join();
                (void)logging.log.finish(200ms);
            }
        }

        EXPECT_TRUE(anchor_stalled);
        EXPECT_TRUE(started_ok);
        EXPECT_TRUE(auth_ok);
        EXPECT_TRUE(connected_ok);
        EXPECT_TRUE(handshake_ok);
        EXPECT_TRUE(session_active_ok);
        EXPECT_TRUE(send1_ok);
        EXPECT_TRUE(entered1_ok);
        EXPECT_TRUE(watchdog_armed.load());
        EXPECT_TRUE(reopened) << "Reopen hung while checkpoint logged on stalled stdout";
        EXPECT_TRUE(ack1_ok);
        EXPECT_GE(media_backpressure_drops, 1U);
        EXPECT_TRUE(deadline_honored) << "Runtime hung instead of honoring deadline on stalled stdout";
        EXPECT_EQ(exit_code, 0);
    }

    // 2. A healthy slow in-flight ACK release (>1s, well inside the 5s kDefaultSendBudget) while
    //    stdout is stalled must not fail the session: once the ACK finishes, sink reopen completes
    //    and subsequent audio continues normally.
    {
        wr::running.store(true);
        int pfd[2]{-1, -1};
        ASSERT_EQ(::pipe(pfd), 0);
        int saved_stdout = ::dup(STDOUT_FILENO);
        ASSERT_GE(saved_stdout, 0);

        {
            const int flags = ::fcntl(pfd[1], F_GETFL);
            ASSERT_GE(flags, 0);
            ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
            std::vector<char> fill(4096, 'x');
            while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
            ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
        }

        ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
        ::close(pfd[1]);
        pfd[1] = -1;

        auto restore_stdout_fd = [&] {
            if (saved_stdout >= 0) {
                ::dup2(saved_stdout, STDOUT_FILENO);
                ::close(saved_stdout);
                saved_stdout = -1;
            }
        };
        auto close_pipe_and_restore_stdout = [&] {
            if (pfd[0] >= 0) {
                ::close(pfd[0]);
                pfd[0] = -1;
            }
            std::this_thread::sleep_for(20ms);
            restore_stdout_fd();
        };
        struct ScopeGuard {
            std::function<void()> cleanup;
            ~ScopeGuard() {
                if (cleanup) cleanup();
            }
        } fd_guard{close_pipe_and_restore_stdout};

        bool anchor_stalled = false;
        bool setup_ok = false;
        std::atomic<bool> ack_held{false};
        std::atomic<bool> released_ok{false};
        bool ack2_ok = false;
        bool reopened = false;
        bool ack3_ok = false;
        bool write3_ok = false;
        bool deadline_honored = false;
        int exit_code = -1;
        bool rt_failed = true;
        std::optional<aa::Error> worker_error;
        std::string drained_stdout;
        std::atomic<bool> stop_fill{false};
        std::atomic<bool> arm_hold_ack{false};
        std::atomic<bool> arm_finish_ack{false};
        std::optional<aa::channels::AvDeliveryId> held_completion;
        std::atomic<std::size_t> filled{0};
        std::thread fill_thread;

        {
            diag::StdoutLogScope logging{wr::running};
            anchor_stalled = !logging.log.submit("{\"event\":\"stall_anchor\"}");

            RuntimeFixture f;
            f.gate->block_first_write = true;
            f.gate->fail_first_write = true;

            struct AckHoldGuard {
                std::mutex mutex;
                audio::AudioRenderWorker* worker{nullptr};
                bool release() {
                    audio::AudioRenderWorker* target = nullptr;
                    {
                        std::lock_guard lock(mutex);
                        target = std::exchange(worker, nullptr);
                    }
                    if (!target) { return false; }
                    target->end_ack_release();
                    return true;
                }
                ~AckHoldGuard() { (void)release(); }
            } ack_hold;

            auto on_before = [&](app::WiredSession& session, bool) {
                if (held_completion && arm_finish_ack.exchange(false)) {
                    (void)session.complete_av_delivery(*held_completion, {});
                    held_completion.reset();
                    released_ok.store(ack_hold.release());
                    return;
                }
                if (!arm_hold_ack.load() || !f.audio_worker->has_completed_for_test()) {
                    return;
                }
                if (arm_hold_ack.exchange(false)) {
                    std::uint64_t epoch = 0;
                    const auto completion = f.audio_worker->take_completion_with_epoch(epoch);
                    if (completion) {
                        std::optional<aa::Error> rel_fail;
                        if (f.audio_worker->try_begin_ack_release(*completion, epoch, rel_fail) ==
                            audio::AudioRenderWorker::AckRelease::send) {
                            held_completion = *completion;
                            {
                                std::lock_guard lock(ack_hold.mutex);
                                ack_hold.worker = f.audio_worker.get();
                            }
                            ack_held.store(true);
                            f.gate->release();
                        }
                    }
                }
            };

            f.start(Clock::now() + 5000ms, on_before);
            const bool started_ok = f.runtime != nullptr && !::testing::Test::HasFatalFailure();
            const bool auth_ok = started_ok && f.backend && f.backend->wait_authorized(1);

            std::unique_ptr<PhonePeer> phone;
            if (auth_ok) {
                auto phone_res = PhonePeer::connect(f.port);
                if (phone_res) {
                    phone = std::move(phone_res).value();
                    phone->handshake_and_open_av(-7, /*start_video=*/false);
                    if (!::testing::Test::HasFatalFailure() &&
                        phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())) &&
                        phone->wait_audio_ack(-7) && f.gate->wait_entered(1)) {
                        setup_ok = true;
                    }
                }
            }

            if (setup_ok) {
                fill_thread = std::thread([&] {
                    const std::string filler(200, 'h');
                    while (!stop_fill.load() && wr::running.load()) {
                        if (logging.log.submit(filler)) break;
                        ++filled;
                    }
                });
                std::size_t stable = filled.load();
                for (int i = 0; i < 40; ++i) {
                    std::this_thread::sleep_for(10ms);
                    const std::size_t now = filled.load();
                    if (now > 0 && now == stable) break;
                    stable = now;
                }

                arm_hold_ack.store(true);
                setup_ok = phone->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms())).has_value();
                const auto hold_wait_deadline = Clock::now() + 1500ms;
                while (setup_ok && !ack_held.load() && Clock::now() < hold_wait_deadline) {
                    std::this_thread::sleep_for(5ms);
                }
                if (ack_held.load()) {
                    // Hold past the old 1s limit while remaining well inside kDefaultSendBudget.
                    std::this_thread::sleep_for(1500ms);
                    arm_finish_ack.store(true);
                    const auto release_deadline = Clock::now() + 1500ms;
                    while (!released_ok.load() && Clock::now() < release_deadline) {
                        std::this_thread::sleep_for(5ms);
                    }
                }
                if (released_ok.load()) {
                    ack2_ok = phone->wait_audio_ack(-7, 1500ms).has_value();
                }

                const auto reopen_deadline = Clock::now() + 2000ms;
                while (released_ok.load() && Clock::now() < reopen_deadline) {
                    {
                        std::lock_guard lock(f.gate->mutex);
                        if (f.gate->sinks_opened >= 2U) {
                            reopened = true;
                            break;
                        }
                    }
                    std::this_thread::sleep_for(5ms);
                }
                if (reopened && phone->send_msg(100, av_data_msg(1'100'000'000ULL, pcm_50ms()))) {
                    ack3_ok = phone->wait_audio_ack(-7, 1500ms).has_value();
                    std::unique_lock lock(f.gate->mutex);
                    write3_ok = f.gate->cv.wait_for(
                        lock, 1500ms, [&] { return f.gate->writes_completed >= 1U; });
                }
            }

            if (started_ok) {
                std::promise<int> exit_promise;
                auto exit_future = exit_promise.get_future();
                std::thread waiter([&] { exit_promise.set_value(f.join_runtime()); });
                if (exit_future.wait_for(8500ms) == std::future_status::ready) {
                    exit_code = exit_future.get();
                    rt_failed = f.runtime->failed;
                    worker_error = f.audio_worker->failure();
                    deadline_honored = true;
                    waiter.join();
                } else {
                    wr::running.store(false);
                    stop_fill.store(true);
                    (void)ack_hold.release();
                    close_pipe_and_restore_stdout();
                    waiter.join();
                }
            } else {
                wr::running.store(false);
                stop_fill.store(true);
                close_pipe_and_restore_stdout();
            }
            (void)ack_hold.release();
            if (phone) phone->close();
            stop_fill.store(true);
            if (fill_thread.joinable()) fill_thread.join();

            if (pfd[0] >= 0) {
                std::thread reader([&] {
                    char buf[4096];
                    for (;;) {
                        const ssize_t n = ::read(pfd[0], buf, sizeof(buf));
                        if (n > 0) {
                            drained_stdout.append(buf, static_cast<std::size_t>(n));
                        } else if (n < 0 && errno == EINTR) {
                            continue;
                        } else {
                            break;
                        }
                    }
                });
                (void)logging.log.finish(2500ms);
                restore_stdout_fd();
                reader.join();
                ::close(pfd[0]);
                pfd[0] = -1;
            }
        }

        EXPECT_TRUE(anchor_stalled);
        EXPECT_TRUE(setup_ok);
        EXPECT_TRUE(ack_held.load());
        EXPECT_TRUE(released_ok.load());
        EXPECT_TRUE(ack2_ok);
        EXPECT_TRUE(reopened) << "Healthy >1s in-flight ACK inside send budget failed reopen";
        EXPECT_TRUE(ack3_ok);
        EXPECT_TRUE(write3_ok);
        EXPECT_FALSE(worker_error.has_value());
        EXPECT_TRUE(deadline_honored);
        EXPECT_FALSE(rt_failed);
        EXPECT_EQ(exit_code, 0);
        EXPECT_EQ(drained_stdout.find("\"outcome\":\"reopen_ack_timeout\""), std::string::npos);
    }

    // 3. An in-flight ACK release remains held past the derived reopen bound while stdout is fully
    //    stalled: reopen wait must wait past kDefaultSendBudget, time out within the bound, latch
    //    timeout, and fail the session through clear-running-first instead of hanging forever.
    {
        wr::running.store(true);
        int pfd[2]{-1, -1};
        ASSERT_EQ(::pipe(pfd), 0);
        int saved_stdout = ::dup(STDOUT_FILENO);
        ASSERT_GE(saved_stdout, 0);

        {
            const int flags = ::fcntl(pfd[1], F_GETFL);
            ASSERT_GE(flags, 0);
            ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags | O_NONBLOCK), 0);
            std::vector<char> fill(4096, 'x');
            while (::write(pfd[1], fill.data(), fill.size()) > 0) {}
            ASSERT_EQ(::fcntl(pfd[1], F_SETFL, flags), 0);
        }

        ASSERT_EQ(::dup2(pfd[1], STDOUT_FILENO), STDOUT_FILENO);
        ::close(pfd[1]);
        pfd[1] = -1;

        auto restore_stdout_fd = [&] {
            if (saved_stdout >= 0) {
                ::dup2(saved_stdout, STDOUT_FILENO);
                ::close(saved_stdout);
                saved_stdout = -1;
            }
        };
        auto close_pipe_and_restore_stdout = [&] {
            if (pfd[0] >= 0) {
                ::close(pfd[0]);
                pfd[0] = -1;
            }
            std::this_thread::sleep_for(20ms);
            restore_stdout_fd();
        };
        struct ScopeGuard {
            std::function<void()> cleanup;
            ~ScopeGuard() {
                if (cleanup) cleanup();
            }
        } fd_guard{close_pipe_and_restore_stdout};

        bool anchor_stalled = false;
        bool setup_ok = false;
        std::future_status wait_status = std::future_status::timeout;
        int exit_code = -1;
        bool rt_failed = false;
        bool rt_stopping = false;
        bool running_after = true;
        bool ack_held = false;
        Clock::time_point hold_began{};
        Clock::duration stuck_elapsed{};
        std::optional<aa::Error> worker_error;
        std::optional<audio::FailureContext> worker_context;
        std::string drained_stdout;
        std::atomic<bool> stop_fill{false};
        std::atomic<bool> arm_hold_ack{false};
        std::atomic<std::size_t> filled{0};
        std::thread fill_thread;

        {
            diag::StdoutLogScope logging{wr::running};
            anchor_stalled = !logging.log.submit("{\"event\":\"stall_anchor\"}");

            RuntimeFixture f;
            f.gate->block_first_write = true;
            f.gate->fail_first_write = true;

            struct AckHoldGuard {
                audio::AudioRenderWorker* worker{nullptr};
                ~AckHoldGuard() {
                    if (worker) { worker->end_ack_release(); }
                }
            } ack_hold;

            auto on_before = [&](app::WiredSession&, bool) {
                if (!arm_hold_ack.load() || !f.audio_worker->has_completed_for_test()) {
                    return;
                }
                if (arm_hold_ack.exchange(false)) {
                    std::uint64_t epoch = 0;
                    const auto completion = f.audio_worker->take_completion_with_epoch(epoch);
                    if (completion) {
                        std::optional<aa::Error> rel_fail;
                        if (f.audio_worker->try_begin_ack_release(*completion, epoch, rel_fail) ==
                            audio::AudioRenderWorker::AckRelease::send) {
                            ack_hold.worker = f.audio_worker.get();
                            ack_held = true;
                            hold_began = Clock::now();
                            f.gate->release();
                        }
                    }
                }
            };
            // Long 20s deadline so Runtime can only exit promptly via bounded reopen timeout.
            f.start(Clock::now() + 20s, on_before);
            const bool started_ok = f.runtime != nullptr && !::testing::Test::HasFatalFailure();
            const bool auth_ok = started_ok && f.backend && f.backend->wait_authorized(1);

            std::unique_ptr<PhonePeer> phone;
            if (auth_ok) {
                auto phone_res = PhonePeer::connect(f.port);
                if (phone_res) {
                    phone = std::move(phone_res).value();
                    phone->handshake_and_open_av(-7);
                    if (!::testing::Test::HasFatalFailure() &&
                        phone->send_msg(100, av_data_msg(1'000'000'000ULL, pcm_50ms())) &&
                        phone->wait_audio_ack(-7) && f.gate->wait_entered(1)) {
                        setup_ok = true;
                    }
                }
            }

            if (setup_ok) {
                fill_thread = std::thread([&] {
                    const std::string filler(200, 'b');
                    while (!stop_fill.load() && wr::running.load()) {
                        if (logging.log.submit(filler)) break;
                        ++filled;
                    }
                });
                std::size_t stable = filled.load();
                for (int i = 0; i < 40; ++i) {
                    std::this_thread::sleep_for(10ms);
                    const std::size_t now = filled.load();
                    if (now > 0 && now == stable) break;
                    stable = now;
                }

                arm_hold_ack.store(true);
                setup_ok = phone->send_msg(100, av_data_msg(1'050'000'000ULL, pcm_50ms())).has_value();
            }

            if (started_ok) {
                std::promise<int> done_promise;
                auto done_future = done_promise.get_future();
                std::thread waiter([&] { done_promise.set_value(f.join_runtime()); });
                wait_status = done_future.wait_for(
                    audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout +
                    std::chrono::milliseconds{3000});
                if (wait_status == std::future_status::ready) {
                    stuck_elapsed = Clock::now() - hold_began;
                    exit_code = done_future.get();
                    rt_failed = f.runtime->failed;
                    rt_stopping = f.runtime->stopping;
                    running_after = wr::running.load();
                    worker_error = f.audio_worker->failure();
                    worker_context = f.audio_worker->failure_context();
                    waiter.join();
                } else {
                    wr::running.store(false);
                    stop_fill.store(true);
                    if (ack_hold.worker) {
                        std::exchange(ack_hold.worker, nullptr)->end_ack_release();
                    }
                    close_pipe_and_restore_stdout();
                    waiter.join();
                }
            } else {
                wr::running.store(false);
                stop_fill.store(true);
                close_pipe_and_restore_stdout();
            }
            if (ack_hold.worker) {
                std::exchange(ack_hold.worker, nullptr)->end_ack_release();
            }
            if (phone) phone->close();
            stop_fill.store(true);
            if (fill_thread.joinable()) fill_thread.join();

            if (pfd[0] >= 0) {
                std::thread reader([&] {
                    char buf[4096];
                    for (;;) {
                        const ssize_t n = ::read(pfd[0], buf, sizeof(buf));
                        if (n > 0) {
                            drained_stdout.append(buf, static_cast<std::size_t>(n));
                        } else if (n < 0 && errno == EINTR) {
                            continue;
                        } else {
                            break;
                        }
                    }
                });
                (void)logging.log.finish(2500ms);
                restore_stdout_fd();
                reader.join();
                ::close(pfd[0]);
                pfd[0] = -1;
            }
        }

        EXPECT_TRUE(anchor_stalled);
        EXPECT_TRUE(setup_ok);
        EXPECT_TRUE(ack_held);
        EXPECT_EQ(wait_status, std::future_status::ready)
            << "Reopen hung forever waiting for in-flight ACK release";
        EXPECT_GE(stuck_elapsed, aa::core::kDefaultSendBudget);
        EXPECT_LE(stuck_elapsed,
                  audio::AudioRenderWorker::kDefaultAckReleaseDrainTimeout +
                      std::chrono::milliseconds{2500});
        EXPECT_EQ(exit_code, 1);
        EXPECT_TRUE(rt_failed);
        EXPECT_TRUE(rt_stopping);
        EXPECT_FALSE(running_after);
        ASSERT_TRUE(worker_error.has_value());
        EXPECT_EQ(worker_error->code(), aa::ErrorCode::timeout);
        ASSERT_TRUE(worker_context.has_value());
        EXPECT_EQ(worker_context->origin, audio::AudioFailureOrigin::reopen_ack_timeout);
        EXPECT_NE(drained_stdout.find("\"origin\":\"reopen_ack_timeout\""), std::string::npos);
        EXPECT_NE(drained_stdout.find("\"outcome\":\"reopen_ack_timeout\""), std::string::npos);
    }
}

// #155 F4: wireless runtime end-to-end catch-up test with catch-up watermark
// explicitly configured to 90 ms; verifies post-stall burst survival and
// audio_catch_up JSONL emission parsed by EventParser in test_audio_worker_telemetry.py.
TEST(WirelessAudioRuntime, ConfiguredCatchUpPostStallBurstTelemetryParsesInCollector) {
    StdoutCapture capture;
    std::string output;
    int exit_code = -1;
    {
        RuntimeFixture f;
        f.gate->populate_playback_slot = true;
        f.audio_catch_up_watermark = aa::core::Nanoseconds{90'000'000};
        ASSERT_NO_FATAL_FAILURE(f.start(Clock::now() + 15s));
        ASSERT_TRUE(f.backend->wait_authorized(1));

        auto phone_res = PhonePeer::connect(f.port);
        ASSERT_TRUE(phone_res);
        auto phone = std::move(phone_res).value();
        ASSERT_NO_FATAL_FAILURE(phone->handshake_and_open_av(-7));

        const std::vector<std::byte> chunk_42ms(8192, std::byte{0x24});
        for (std::uint64_t i = 0; i < 16; ++i) {
            ASSERT_TRUE(phone->send_msg(
                100, av_data_msg(1'000'000'000ULL + i * 42'666'667ULL, chunk_42ms)));
            ASSERT_TRUE(phone->wait_audio_ack(-7, 2s));
        }
        ASSERT_TRUE(f.audio_worker->wait_idle(Clock::now() + 2s));
        EXPECT_FALSE(f.audio_worker->failure().has_value());

        EXPECT_TRUE(f.consumer_client->stop_projection());
        phone->close();
        exit_code = f.stop_and_join();
    }
    output = capture.stop();
    maybe_dump_jsonl("catch_up_burst", output);

    EXPECT_EQ(exit_code, 0) << output;
    EXPECT_EQ(output.find("\"event\":\"err\""), std::string::npos) << output;
    EXPECT_NE(output.find("\"event\":\"audio_catch_up\",\"frames\":"), std::string::npos) << output;
}

} // namespace
