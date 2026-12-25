// SPDX-License-Identifier: GPL-3.0-or-later
// TEST-ONLY runnable receiver-side integration (task 24 F4): a small binary
// that owns the task-21 D-Bus name/object through ControlBusService and
// dispatches continuously from its own event loop at the documented idle
// refresh interval (ControlBusService::kIdleOwnerRefreshInterval), serves the
// task-22 replay fixture over the video channel and receives display input
// from the task-24 input endpoint. It exists so the SHIPPED aa-dummy-display
// can be exercised end-to-end outside the gtest harness - this is test-only
// tooling, not the production receiver (that is later task scope).
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/Contract.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/InputChannel.hpp>
#include <aa/ipc/InputSocket.hpp>
#include <aa/ipc/PairingGate.hpp>
#include <aa/ipc/VideoChannel.hpp>
#include <aa/ipc/VideoSocket.hpp>

#include "annexb_units.hpp"
#include "../media_playout_options.hpp"

#include "../../src/ipc/dbus_adapter/BusConnection.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <poll.h>
#include <signal.h>
#include <unistd.h>

namespace {

using aa::core::Milliseconds;

std::atomic<bool> running{true};
std::mutex log_mutex;

void log_line(const std::string& json) {
    const std::lock_guard<std::mutex> lock(log_mutex);
    std::fputs(json.c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void on_signal(int) { running.store(false); }

class SequenceIds final : public aa::ipc::PairingIdSource {
public:
    [[nodiscard]] aa::core::PairingRequestId next() override {
        return aa::core::PairingRequestId{next_++};
    }

private:
    std::uint64_t next_{1000};
};

class RejectPhones final : public aa::ipc::PhoneDirectory {
public:
    [[nodiscard]] aa::core::Result<void> forget(aa::core::PhoneId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }

    // Task-27 PhoneDirectory seam (fail-closed): pairing is always rejected,
    // cancellation is a no-op, nothing ever expires and no pending pairing can
    // ever be invalidated because none can ever be created. These are the
    // required overrides now that the seam has landed in this tree.
    [[nodiscard]] aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    [[nodiscard]] aa::core::Result<aa::core::PhoneId> pairing_confirmed(
        aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    [[nodiscard]] std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    [[nodiscard]] std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override {
        return {};
    }
};

std::string event_input(const aa::ipc::InputEvent& event) {
    if (const auto* key = std::get_if<aa::ipc::KeyEvent>(&event)) {
        return std::string("{\"event\":\"input\",\"kind\":\"key\",\"keycode\":") +
               std::to_string(key->keycode) + ",\"pressed\":" + (key->pressed ? "true" : "false") +
               "}";
    }
    const auto& touch = std::get<aa::ipc::TouchEvent>(event);
    const char* action = touch.action == aa::ipc::TouchAction::down
                             ? "down"
                             : (touch.action == aa::ipc::TouchAction::move ? "move" : "up");
    return std::string("{\"event\":\"input\",\"kind\":\"touch\",\"x\":") + std::to_string(touch.x) +
           ",\"y\":" + std::to_string(touch.y) + ",\"action\":\"" + action + "\"}";
}

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input.is_open()) {
        return {};
    }
    const auto size = input.tellg();
    if (size <= 0) {
        return {};
    }
    input.seekg(0);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    if (!input.read(reinterpret_cast<char*>(data.data()), size)) {
        return {};
    }
    return data;
}

// Serves the replay fixture to each accepted display-side video consumer.
void serve_video(aa::ipc::VideoServer& server, const std::vector<aatestreceiver::AnnexBUnit>& units) {
    while (running.load()) {
        auto producer = server.accept_consumer(Milliseconds{200});
        if (!producer) {
            continue;
        }
        log_line("{\"event\":\"video_accepted\"}");
        std::size_t sent = 0;
        for (std::size_t index = 0; index < units.size() && running.load(); ++index) {
            const auto status = producer.value().send_access_unit(aa::ipc::VideoSendRequest{
                static_cast<std::uint64_t>(index),
                5'000'000'000ULL + static_cast<std::uint64_t>(index) * 33'333'333ULL,
                units[index].idr, units[index].data});
            if (!status.has_value()) {
                break;
            }
            ++sent;
        }
        producer.value().close();
        log_line("{\"event\":\"video_sent\",\"units\":" + std::to_string(sent) + "}");
    }
}

// --pace: the fixture looped at a fixed rate for a fixed time (#85's synthetic
// matrix, tools/perf/aa_synthetic_matrix.py), instead of once at full speed.
struct Pace final {
    aa::protocol::VideoProfile profile{};
    std::uint64_t duration_ms{};
};

// Serves one consumer and stops. The wire timestamp of an access unit is the
// CLOCK_MONOTONIC time it is due, so a paint minus its timestamp is the whole
// socket, decode and presentation delay. A full socket holds a unit within the
// real receiver's backpressure budget, then drops to the next IDR.
void serve_paced(aa::ipc::VideoServer& server, const std::vector<aatestreceiver::AnnexBUnit>& units,
                 const Pace& pace) {
    using Clock = std::chrono::steady_clock;
    aa::core::Result<aa::ipc::VideoProducer> accepted{aa::Error{aa::ErrorCode::timeout}};
    while (running.load() && !accepted) {
        accepted = server.accept_consumer(Milliseconds{200});
    }
    if (!accepted) {
        return;
    }
    auto& producer = accepted.value();
    if (const auto sized = producer.configure_send_buffer(pace.profile)) {
        log_line(aa::ipc::video_socket_buffer_json("send", sized.value(), pace.profile));
    }
    producer.set_observer([](const aa::ipc::VideoEndpoint& event) {
        log_line(aa::ipc::video_endpoint_json(event));
    });
    const auto hold = aa::ipc::recommended_backpressure_budget(pace.profile).max_age;
    const std::uint64_t fps = pace.profile.fps;
    const std::uint64_t total = pace.duration_ms * fps / 1000;
    const auto start = Clock::now() + std::chrono::milliseconds{200};
    const auto ns = [](Clock::time_point at) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count());
    };
    log_line("{\"event\":\"pace_started\",\"start_ns\":" + std::to_string(ns(start)) + ",\"fps\":" +
             std::to_string(fps) + ",\"units\":" + std::to_string(total) + "}");
    std::uint64_t offered = 0;
    std::uint64_t sent = 0;
    bool connected = true;
    for (std::uint64_t frame = 0; frame < total && connected && running.load(); ++frame) {
        const auto due = start + std::chrono::nanoseconds{frame * 1'000'000'000ULL / fps};
        std::this_thread::sleep_until(due);
        const auto& unit = units[frame % units.size()];
        ++offered;
        while (running.load()) {
            const auto status = producer.try_send_access_unit(
                aa::ipc::VideoSendRequest{frame, ns(due), unit.idr, unit.data, pace.profile});
            if (!status) {
                connected = false;
                break;
            }
            if (status.value() != aa::ipc::TrySendStatus::would_block) {
                sent += status.value() == aa::ipc::TrySendStatus::sent ? 1U : 0U;
                break;
            }
            if (Clock::now() - due >= hold) {
                producer.enter_waiting_idr_on_backpressure();
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }
    const auto backpressure = producer.backpressure_events();
    producer.close();
    log_line("{\"event\":\"video_sent\",\"units\":" + std::to_string(sent) + ",\"offered\":" +
             std::to_string(offered) + ",\"backpressure\":" + std::to_string(backpressure) +
             ",\"connected\":" + (connected ? "true" : "false") + "}");
}

// Receives normalized input from the display-side sender: the typed endpoint
// todo 26's input service will consume.
void serve_input(aa::ipc::InputServer& server) {
    while (running.load()) {
        auto endpoint = server.accept_sender(Milliseconds{200});
        if (!endpoint) {
            continue;
        }
        log_line("{\"event\":\"input_accepted\"}");
        while (running.load()) {
            auto event = endpoint.value().receive(Milliseconds{200});
            if (!event) {
                if (event.error().code() == aa::ErrorCode::timeout) {
                    continue;
                }
                break;
            }
            log_line(event_input(event.value()));
        }
        endpoint.value().close();
    }
}

// TEST-ONLY scripted contract receiver (executable gate, PR #36 fix round):
// a raw BusConnection owning the
// REAL contract name on the private dbus-run-session bus, answering the wire
// contract via read_message()/send_reply() like the controller tests do.
// It can reject the first stop or the first two registrations, then accept
// the retry. Contract calls are logged for the executable tests.
class ScriptedContract final {
public:
    static std::unique_ptr<ScriptedContract> start(std::string_view mode) {
        auto scripted = std::unique_ptr<ScriptedContract>(new ScriptedContract(mode));
        auto connected = aa::ipc::dbus_adapter::BusConnection::connect_session();
        if (!connected.has_value()) {
            return nullptr;
        }
        scripted->connection_.emplace(std::move(connected.value()));
        if (!scripted->request_contract_name()) {
            return nullptr;
        }
        scripted->worker_ = std::thread([ptr = scripted.get()] { ptr->run(); });
        return scripted;
    }

    ~ScriptedContract() {
        running_.store(false);
        if (worker_.joinable()) {
            worker_.join();
        }
        if (connection_.has_value()) {
            static_cast<void>(connection_->release_name(
                aa::ipc::BusName{std::string{aa::ipc::kContractBusName}}));
            connection_.reset();
        }
    }

    ScriptedContract(const ScriptedContract&) = delete;
    ScriptedContract& operator=(const ScriptedContract&) = delete;

    [[nodiscard]] std::size_t start_calls() const { return starts_.load(); }
    [[nodiscard]] std::size_t stop_calls() const { return stops_.load(); }

private:
    explicit ScriptedContract(std::string_view mode) : mode_(mode) {}

    bool request_contract_name() {
        namespace bus = aa::ipc::dbus_adapter;
        const aa::ipc::BusName name{std::string{aa::ipc::kContractBusName}};
        if (mode_ != "queue-for-owner") {
            return connection_->request_name(name).has_value();
        }
        // Queue behind the current receiver. The daemon transfers the name
        // directly to this connection when the current owner releases it.
        const aa::ipc::BusName daemon{"org.freedesktop.DBus"};
        bus::MessageWriter request;
        request.destination(daemon.value).interface_name(daemon.value).path("/org/freedesktop/DBus")
            .member("RequestName").body_signature("su").put_string(name.value).put_u32(0);
        const auto serial = connection_->send_message(bus::MessageType::method_call, request);
        if (!serial) {
            return false;
        }
        const auto reply = connection_->await_reply(serial.value(), daemon);
        if (!reply) {
            return false;
        }
        constexpr std::uint32_t kInQueue = 2;
        const auto outcome = bus::reply_u32(reply.value());
        return outcome && outcome.value() == kInQueue;
    }

    void handle(const aa::ipc::dbus_adapter::ParsedMessage& message) {
        namespace bus = aa::ipc::dbus_adapter;
        aa::ipc::OutboundReply out{};
        const std::string member = message.member;
        if (member == "RegisterConsumer") {
            out.body = std::uint64_t{1};
            if (mode_ == "reject-first-registrations" && ++registrations_ <= 2) {
                out.is_error = true;
                out.error_name = "org.custom.AndroidAutoReceiver1.Error.ConsumerRejected";
                out.body = std::string{"scripted registration rejection"};
            }
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
            log_line("{\"event\":\"call\",\"member\":\"RegisterConsumer\",\"monotonic_ns\":" +
                     std::to_string(ns) + "}");
        } else if (member == "GetState") {
            // The stateful script: the same consumer (1) reports "projecting"
            // while the rejected stop leaves inactivity unconfirmed, and
            // "stopped" once the retry is accepted.
            const bool projecting = projecting_.load();
            out.body = aa::ipc::StateSnapshot{
                projecting ? aa::ipc::ProjectionState::projecting
                           : aa::ipc::ProjectionState::stopped,
                aa::core::ConsumerId{1}};
            log_line(std::string("{\"event\":\"call\",\"member\":\"GetState\",\"projection\":\"") +
                     (projecting ? "projecting" : "stopped") + "\",\"consumer\":1}");
        } else if (member == "StartProjection") {
            ++starts_;
            projecting_.store(true);
            log_line("{\"event\":\"call\",\"member\":\"StartProjection\"}");
            log_line("{\"event\":\"state\",\"projection\":\"projecting\",\"consumer\":1}");
        } else if (member == "StopProjection") {
            ++stops_;
            if (mode_ == "reject-first-stop" && stops_.load() == 1) {
                // REJECT the first stop with the typed error reply (the
                // DummyDisplayStopRecovery (a) shape).
                out.is_error = true;
                out.error_name = "org.custom.AndroidAutoReceiver1.Error.IllegalTransition";
                out.body = std::string{"scripted stop rejection"};
                log_line("{\"event\":\"call\",\"member\":\"StopProjection\",\"reply\":\"error\"}");
                static_cast<void>(
                    connection_->send_reply(message.serial, aa::ipc::BusName{message.sender}, out));
                return;
            }
            // ACCEPT the stop retry: GetState reports stopped from here.
            projecting_.store(false);
            log_line("{\"event\":\"call\",\"member\":\"StopProjection\",\"reply\":\"ok\"}");
            log_line("{\"event\":\"state\",\"projection\":\"stopped\",\"consumer\":1}");
        } else {
            log_line("{\"event\":\"call\",\"member\":" + quote(member) + "}");
        }
        static_cast<void>(
            connection_->send_reply(message.serial, aa::ipc::BusName{message.sender}, out));
    }

    void run() {
        namespace bus = aa::ipc::dbus_adapter;
        while (running_.load()) {
            // Fast-wakeup poll (the DummyDisplayStopRecovery pattern): bounded
            // teardown without touching the production read timeout.
            ::pollfd descriptor{connection_->native_handle(), POLLIN, 0};
            const int ready = ::poll(&descriptor, 1, 100);
            if (!running_.load()) {
                break;
            }
            if (ready <= 0) {
                continue;
            }
            auto message = connection_->read_message();
            if (!message.has_value()) {
                if (message.error().code() == aa::ErrorCode::transport_message_dropped) {
                    continue;
                }
                // Malformed/incomplete frames close the connection. Never
                // poll a dead descriptor in a loop after a framing failure.
                break;
            }
            if (message.value().type != bus::MessageType::method_call) {
                continue;
            }
            handle(message.value());
        }
    }

    static std::string quote(const std::string& value) {
        std::string out = "\"";
        out.append(value);
        out += "\"";
        return out;
    }

    std::string mode_;
    unsigned registrations_{0};
    std::optional<aa::ipc::dbus_adapter::BusConnection> connection_{};
    std::atomic<bool> running_{true};
    std::atomic<bool> projecting_{false};
    std::atomic<std::size_t> starts_{0};
    std::atomic<std::size_t> stops_{0};
    std::thread worker_{};
};

} // namespace

int main(int argc, char** argv) {
    static const char* const kUsage =
        "usage: aa-test-receiver --video-socket P --input-socket P --fixture P"
        " [--mode reject-first-stop|reject-first-registrations|queue-for-owner]"
        " [--pace WxH@FPS:CODEC --duration-ms N]\n";
    std::string video_socket;
    std::string input_socket;
    std::string fixture;
    std::string_view scripted_mode;
    std::optional<aa::protocol::VideoProfile> pace_profile;
    std::uint64_t duration_ms = 0;
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--video-socket") == 0 && index + 1 < argc) {
            video_socket = argv[++index];
        } else if (std::strcmp(argv[index], "--input-socket") == 0 && index + 1 < argc) {
            input_socket = argv[++index];
        } else if (std::strcmp(argv[index], "--fixture") == 0 && index + 1 < argc) {
            fixture = argv[++index];
        } else if (std::strcmp(argv[index], "--mode") == 0 && index + 1 < argc) {
            scripted_mode = argv[++index];
            if (scripted_mode != "reject-first-stop" && scripted_mode != "reject-first-registrations" &&
                scripted_mode != "queue-for-owner") {
                std::fputs(kUsage, stderr);
                return 2;
            }
        } else if (std::strcmp(argv[index], "--pace") == 0 && index + 1 < argc) {
            const auto profiles = aa::config::parse_video_profiles(argv[++index]);
            if (!profiles || profiles.value().size() != 1) {
                std::fputs(kUsage, stderr);
                return 2;
            }
            pace_profile = profiles.value().front();
        } else if (std::strcmp(argv[index], "--duration-ms") == 0 && index + 1 < argc) {
            // A day at most, which also keeps the frame arithmetic in range.
            if (!aa::tools::parse_uint64_strict(argv[++index], duration_ms) || duration_ms == 0 ||
                duration_ms > 86'400'000) {
                std::fputs(kUsage, stderr);
                return 2;
            }
        } else {
            std::fputs(kUsage, stderr);
            return 2;
        }
    }
    if (video_socket.empty() || input_socket.empty() || fixture.empty() ||
        pace_profile.has_value() != (duration_ms != 0)) {
        std::fputs(kUsage, stderr);
        return 2;
    }

    const auto stream = read_file(fixture);
    const auto units = aatestreceiver::parse_annexb_units(stream);
    if (units.empty()) {
        std::fputs("{\"event\":\"err\",\"detail\":\"fixture\"}\n", stdout);
        return 1;
    }

    SequenceIds ids;
    RejectPhones phones;
    std::unique_ptr<ScriptedContract> scripted{};
    std::optional<aa::ipc::ControlBusService> service{};
    if (!scripted_mode.empty()) {
        scripted = ScriptedContract::start(scripted_mode);
        if (scripted == nullptr) {
            std::fputs("{\"event\":\"err\",\"detail\":\"dbus\"}\n", stdout);
            return 1;
        }
    } else {
        auto started = aa::ipc::ControlBusService::start(
            aa::ipc::ControlBusService::Config{aa::ipc::current_uid()},
            aa::ipc::ControlBusService::Deps{ids, phones});
        if (!started.has_value()) {
            std::fputs("{\"event\":\"err\",\"detail\":\"dbus\"}\n", stdout);
            return 1;
        }
        service.emplace(std::move(started.value()));
    }

    auto video = aa::ipc::VideoServer::listen(
        aa::ipc::VideoSocketPath{video_socket},
        aa::ipc::VideoServerOptions{{}, aa::ipc::current_uid()});
    auto input = aa::ipc::InputServer::listen(aa::ipc::InputSocketPath{input_socket},
                                              aa::ipc::InputServerOptions{aa::ipc::current_uid()});
    if (!video.has_value() || !input.has_value()) {
        std::fputs("{\"event\":\"err\",\"detail\":\"socket\"}\n", stdout);
        return 1;
    }

    const std::string mode_field = scripted_mode.empty()
        ? std::string{} : ",\"mode\":\"" + std::string{scripted_mode} + "\"";
    log_line("{\"event\":\"ready\",\"units\":" + std::to_string(units.size()) + mode_field + "}");

    ::signal(SIGINT, on_signal);
    ::signal(SIGTERM, on_signal);

    std::thread video_thread([&] {
        if (pace_profile) {
            serve_paced(video.value(), units, Pace{*pace_profile, duration_ms});
        } else {
            serve_video(video.value(), units);
        }
    });
    std::thread input_thread(serve_input, std::ref(input.value()));

    std::uint64_t dispatched_total = 0;
    if (scripted) {
        // The scripted contract answers from its own worker thread; the main
        // loop only waits for the shutdown signal.
        while (running.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    } else {
        std::optional<aa::ipc::StateSnapshot> last_state{};
        while (running.load()) {
            // Continuous dispatch event loop at the documented idle refresh
            // interval: cycle() reconciles the consumer owner on each expired
            // idle window exactly as the ControlBusService contract documents.
            auto step = service.value().cycle(aa::ipc::ControlBusService::kIdleOwnerRefreshInterval);
            if (!step.has_value()) {
                break;
            }
            dispatched_total += step.value();
            const auto snapshot = service.value().service().state();
            if (!last_state.has_value() || !(snapshot == *last_state)) {
                last_state = snapshot;
                log_line(std::string("{\"event\":\"state\",\"projection\":\"") +
                         (snapshot.projection == aa::ipc::ProjectionState::projecting
                              ? "projecting"
                              : "stopped") +
                         "\",\"consumer\":" + std::to_string(snapshot.consumer.value) + "}");
            }
        }
    }

    running.store(false);
    video_thread.join();
    input_thread.join();
    if (scripted) {
        log_line("{\"event\":\"stopping\",\"starts\":" +
                 std::to_string(scripted->start_calls()) +
                 ",\"stops\":" + std::to_string(scripted->stop_calls()) + mode_field + "}");
    } else {
        log_line("{\"event\":\"stopping\",\"dispatched\":" + std::to_string(dispatched_total) +
                 ",\"idle_refreshes\":" + std::to_string(service.value().idle_refreshes()) +
                 ",\"unauthorized_peers\":" + std::to_string(input.value().unauthorized_peers()) +
                 "}");
    }
    input.value().close();
    video.value().close();
    if (scripted) {
        scripted.reset();
    } else {
        service.value().close();
    }
    return 0;
}
