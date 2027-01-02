// SPDX-License-Identifier: GPL-3.0-or-later
// Host-only scripted wired peer. The bus thread drives the session and video.
#include "../../tools/ScreenGate.hpp"
#include "../../tools/aa-test-receiver/annexb_units.hpp"
#include "../../tools/wireless-receiver/ManagedVideo.hpp"
#include "../session/Fakes.hpp"
#include "ScriptedAudio.hpp"
#include "harness.hpp"
#include <aa/app/AvAudioRegistration.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aap_protobuf/service/inputsource/message/InputReport.pb.h>
#include <atomic>
#include <cmath>
#include <csignal>
#include <fstream>
#include <iostream>
#include <numbers>
#include <poll.h>
#include <source_location>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;
namespace ipc = aa::ipc;
namespace p = aa::protocol;
namespace tr = aa::transport;
using Clock = std::chrono::steady_clock;
using aa::core::Milliseconds;
using Fixture = std::vector<aatestreceiver::AnnexBUnit>;
volatile std::sig_atomic_t stopped{};
void stop(int) { stopped = 1; }

template <class T>
void check(const T &result, std::source_location at = std::source_location::current()) {
    if (!result)
        throw std::runtime_error("script failed at line " + std::to_string(at.line()));
}

struct Directory final : ipc::PhoneDirectory, ipc::PairingIdSource {
    aa::core::PairingRequestId next() override { return {1}; }
    aa::core::Result<void> forget(aa::core::PhoneId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    aa::core::Result<std::vector<std::map<std::string, std::string>>> list_phones() const override {
        return std::vector<std::map<std::string, std::string>>{
            {{"phone_id", "7"}, {"transport", "wired"}}};
    }
    aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    aa::core::Result<aa::core::PhoneId> pairing_confirmed(aa::core::PairingRequestId) override {
        return aa::Error{aa::ErrorCode::invalid_argument};
    }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override { return {}; }
};

// 40 ms of 500 Hz S16LE stereo. An integral number of cycles makes the
// repeated chunk continuous and easy to identify in a monitor recording.
std::vector<std::byte> tone() {
    std::vector<std::byte> chunk(10);
    for (int i = 0; i < 1920; ++i) {
        const auto value = static_cast<std::int16_t>(6000 * std::sin(i * std::numbers::pi / 48));
        for (int channel = 0; channel < 2; ++channel) {
            chunk.push_back(static_cast<std::byte>(value & 255));
            chunk.push_back(static_cast<std::byte>((value >> 8) & 255));
        }
    }
    return chunk;
}

// The wired reader can block for the lifetime of an input connection.
// Keep it off the dispatch thread and join it before retiring the session.
struct ManagedInput {
    aa::tools::ScreenInputQueue queue;
    std::atomic<bool> running{true}, live{false};
    std::atomic<std::uint64_t> retired_epoch{};
    std::thread reader;

    explicit ManagedInput(ipc::InputServer &server) {
        queue.set_visible(false);
        reader = std::thread([this, &server] {
            while (running.load())
                aa::tools::run_managed_wired_input_iteration(server, queue, running, live,
                                                             retired_epoch);
        });
    }

    ~ManagedInput() {
        running.store(false);
        reader.join();
    }

    bool retired() const { return !live.load() && retired_epoch.load() >= queue.snapshot().epoch; }
};

struct Projection {
    aa::session::test::MapTrustStore trust;
    aa::session::SteadyClock clock;
    wiredtest::CaptureSink capture;
    aa::diagnostics::Diagnostics diagnostics{capture};
    wiredtest::ScriptedTransport transport;
    aa::wired_receiver::VideoOutlet outlet{[](const std::string &) {}};
    std::optional<aa::audio::AudioRenderWorker> audio;
    std::optional<scripted::Audio> managed_audio;

    aa::app::WiredSession session;
    wiredtest::FakeHandshakeCipher *cipher{};
    aa::tools::ScreenGate gate;
    std::optional<ipc::InputEndpoint> endpoint;
    std::optional<ManagedInput> managed_input;
    std::uint64_t installed{};
    bool negotiated{};
    Clock::time_point start{};
    std::chrono::milliseconds next_audio{};
    std::chrono::nanoseconds next_video{};
    std::size_t index{};
    std::vector<std::byte> pcm{tone()};

    void receive(std::uint8_t channel, std::vector<std::byte> payload) {
        auto frames = tr::encode_message({channel, tr::MessageKind::specific, std::move(payload)},
                                         tr::Encryption::encrypted, cipher);
        check(frames);
        for (auto &frame : frames.value()) {
            transport.push_inbound(std::move(frame));
            check(session.poll_transport());
        }
    }

    scripted::Audio::Receive sink() {
        return [this](std::uint8_t channel, std::vector<std::byte> payload) {
            receive(channel, std::move(payload));
        };
    }

    // Managed mode has no sound output of its own: `control` takes it.
    static aa::app::WiredSessionConfig session_config(ipc::AudioControl *control,
                                                      std::optional<scripted::Audio> &audio) {
        aa::app::WiredSessionConfig config;
        if (control)
            config.on_audio_focus = [control, &audio](p::AudioFocusRequestType type)
                -> aa::core::Result<void> {
                audio->phone_focus(static_cast<std::uint32_t>(type));
                return {};
            };
        return config;
    }

    explicit Projection(ipc::AudioControl *control)
        : session{{trust, clock, diagnostics}, session_config(control, managed_audio)},
          gate(control != nullptr) {
        if (control) {
            managed_audio.emplace(*control);
        } else {
            // Like the wired worker, open the sink before display admission.
            // Only negotiated phone channels can supply PCM.
            audio.emplace(aa::audio::pcm_router_config());
            check(audio->ready());
        }
    }

    void negotiate(aa::config::ContentMargins &margins, ipc::InputServer &server) {
        const bool managed = !audio;
        const auto phone = aa::session::test::kApprovedId;
        trust.set(phone, aa::trust::Decision::approved);
        auto services = wiredtest::golden_services();
        auto &video = std::get<p::VideoConfiguration>(services.front().configuration);
        const auto screen = margins.begin(margins.supported(), false);
        check(screen);
        video.screen = *screen;
        if (managed) {
            services.erase(services.begin() + 1);
            for (auto &service : scripted::Audio::services())
                services.push_back(std::move(service));
        } else {
            services.push_back({p::ServiceKey{102}, p::ChannelRole::guidance_audio,
                                p::AudioConfiguration{{{16000, 16, 1}}}});
            services.push_back({p::ServiceKey{103}, p::ChannelRole::system_audio,
                                p::AudioConfiguration{{{16000, 16, 1}}}});
        }
        check(session.configure(services));
        check(session.register_av_sink(p::ChannelRole::video, outlet));
        if (audio)
            check(aa::app::register_deferred_audio_sinks(session, *audio));
        if (managed_audio)
            check(managed_audio->register_sinks(session));
        session.attach_transport(&transport);
        auto owned = std::make_unique<wiredtest::FakeHandshakeCipher>();
        cipher = owned.get();
        session.attach_cipher(std::move(owned));
        using aa::session::Event;
        check(session.apply(Event::start_discovery));
        check(session.phone_discovered(phone));
        check(session.apply(Event::transport_ready));
        wiredtest::walk_auth(session, transport);
        check(session.authenticated());
        transport.push_inbound(wiredtest::discovery_request_frame());
        check(session.poll_transport());
        for (int id : {99, 100, 101, 102, 103}) {
            if (!managed && id > 101)
                continue;
            transport.push_inbound(wiredtest::open_request_frame(id));
            check(session.poll_transport());
        }
        receive(99, p::encode(p::AvSinkSetup{p::AvSinkCodec::h264}).value());
        receive(99, p::encode(p::AvSinkStart{1, 0}).value());
        margins.select(aa::config::ScreenExtent{1280, 720});
        if (audio) {
            receive(100, p::encode(p::AvSinkSetup{p::AvSinkCodec::pcm}).value());
            receive(100, p::encode(p::AvSinkStart{2, 0}).value());
        }
        check(session.apply(Event::negotiation_succeeded));
        outlet.set_idr_recovery({[this] { return session.video_projecting(); },
                                 [this] {
                                     index = 0;
                                     return session.request_video_idr();
                                 },
                                 [] { return Clock::now(); }});
        if (managed) {
            managed_input.emplace(server);
            managed_audio->begin(sink());
        }
        start = Clock::now();
        negotiated = true;
    }

    void report_touch() {
        namespace msg = aap_protobuf::service::inputsource::message;
        auto frame = tr::decode_frame(transport.last_sent());
        check(frame && frame.value().header.channel == 101);
        auto bytes = cipher->open(frame.value().payload);
        check(bytes && bytes.value().size() > 2);
        msg::InputReport report;
        check(report.ParseFromArray(bytes.value().data() + 2,
                                    static_cast<int>(bytes.value().size() - 2)));
        if (!report.has_touch_event())
            return;
        const auto &event = report.touch_event();
        const auto &point = event.pointer_data(0);
        const char *action = event.action() == msg::ACTION_DOWN ? "down"
                             : event.action() == msg::ACTION_UP ? "up"
                                                                : "move";
        std::cout << R"({"event":"touch","action":")" << action << R"(","x":)" << point.x()
                  << R"(,"y":)" << point.y() << "}" << std::endl;
    }

    void input(ipc::InputServer &server) {
        if (managed_input) {
            for (int n = 0; n < 32; ++n) {
                auto event = managed_input->queue.pop();
                if (!event)
                    break;
                if (session.submit_input(*event))
                    report_touch();
            }
            return;
        }
        if (!endpoint) {
            auto client = server.accept_sender(Milliseconds{0});
            if (!client)
                return;
            endpoint.emplace(std::move(client.value()));
        }
        for (int n = 0; n < 32; ++n) {
            auto event = endpoint->receive(Milliseconds{0});
            if (!event) {
                if (event.error().code() != aa::ErrorCode::timeout)
                    endpoint.reset();
                break;
            }
            if (gate.visible() && session.submit_input(event.value()))
                report_touch();
        }
    }

    void step(ipc::ControlService &control, aa::wireless_receiver::ManagedVideoBroker &broker,
              ipc::InputServer &server, const Fixture &fixture) {
        const bool managed = broker.serialized();
        if (!broker.has_connection() || (managed && !control.screen_gate_open())) {
            if (outlet.attached())
                outlet.clear_producer();
            installed = 0;
        } else if (installed != broker.generation()) {
            auto producer = broker.borrow();
            check(producer);
            outlet.install(std::move(producer.value()));
            installed = broker.generation();
            index = 0;
        }
        const auto generation = control.screen_generation();
        check(gate.service(generation, session, outlet, [&](bool visible) {
            if (managed_input)
                managed_input->queue.set_gate(visible, control.screen_open_token());
            index = 0;
        }));
        if (managed_input && gate.closed_at(generation) && !outlet.attached() &&
            managed_input->retired())
            control.report_screen_receiver_retired(generation);
        if (control.consume_idr_recovery_request())
            check(outlet.request_idr_external("consumer"));
        check(outlet.service_pending());
        input(server);
        if (audio)
            check(aa::app::service_audio_completions(session, *audio));
        if (managed_audio)
            check(managed_audio->step(sink()));
        const auto elapsed = Clock::now() - start;
        if (audio && elapsed >= next_audio && !audio->outstanding()) {
            receive(100, pcm);
            next_audio += 40ms;
        }
        if (elapsed >= next_video) {
            if (gate.visible() && outlet.attached()) {
                std::vector<std::byte> payload(10);
                for (auto byte : fixture[index].data)
                    payload.push_back(static_cast<std::byte>(byte));
                receive(99, std::move(payload));
                index = (index + 1) % fixture.size();
            }
            next_video += 33333333ns;
        }
        // The unit test doubles retain history. Bound it to one dispatch turn.
        capture.jsons.clear();
        transport.clear_sent();
    }
};

// Complete lines that are there now. Nothing is read once stdin has ended.
std::vector<std::string> commands() {
    static std::string buffer;
    static bool open = true;
    std::vector<std::string> lines;
    for (pollfd in{STDIN_FILENO, POLLIN, 0}; open && ::poll(&in, 1, 0) > 0;) {
        char chunk[256];
        const auto size = ::read(STDIN_FILENO, chunk, sizeof chunk);
        if (size < 0 && errno == EINTR)
            continue;
        open = size > 0 && buffer.size() < 4096;
        if (open)
            buffer.append(chunk, static_cast<std::size_t>(size));
    }
    for (std::size_t end; (end = buffer.find('\n')) != std::string::npos; buffer.erase(0, end + 1))
        lines.push_back(buffer.substr(0, end));
    return lines;
}
} // namespace

int main(int argc, char **argv) try {
    const bool managed = argc == 5;
    if (argc != 4 && !managed) {
        std::cerr
            << "usage: aa-scripted-phone FIXTURE VIDEO_SOCKET INPUT_SOCKET [MANAGED_BUS_NAME]\n";
        return 2;
    }
    std::ifstream stream(argv[1], std::ios::binary);
    auto fixture = aatestreceiver::parse_annexb_units({std::istreambuf_iterator<char>(stream), {}});
    check(!fixture.empty() && fixture.front().idr);
    const auto uid = ipc::current_uid();
    auto video = ipc::VideoServer::listen({argv[2]}, {{}, uid, true});
    auto input = ipc::InputServer::listen({argv[3]}, {uid});
    check(video && input);
    Directory directory;
    aa::config::ContentMargins margins{{}, {{{1280, 720}, {800, 480}}}};
    ipc::ProjectionPolicy policy;
    policy.wireless = false;
    ipc::ControlBusService::Config config{uid, true};
    if (managed)
        config.resource_mode = {ipc::ResourceMode::managed, argv[4]};
    // Both are called only while a phone session is up.
    scripted::Audio *sound{};
    ipc::AudioControl audio{{[&](ipc::audio::Byte, std::uint64_t token) { sound->credit(token); },
                             [&](std::uint32_t state, bool unsolicited) {
                                 return sound->focus(state, unsolicited);
                             }}};
    std::optional<Projection> projection;
    ipc::ControlBusService::Deps deps{directory, directory};
    deps.session_active = [&] { return projection && projection->negotiated; };
    deps.projection_policy = &policy;
    deps.content_margins = &margins;
    deps.wired_margins_next_session = true;
    deps.audio = managed ? &audio : nullptr;
    auto bus = ipc::ControlBusService::start(config, deps);
    check(bus);
    auto &control = bus.value().service();
    if (auto *grants = control.resource_grants()) {
        control.observe_phones(ipc::ProjectionTransport::wired, {{7}});
        // This process starts with no hardware or previous attachments.
        for (auto kind : ipc::kAllResources)
            if (auto fence = grants->pending_retire_fence(kind))
                check(grants->report_baseline_clean(*fence));
    }
    aa::wireless_receiver::ManagedVideoBroker broker;
    broker.set_serialized(managed);
    std::optional<ipc::SessionSelection> selected;
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
    std::cout << R"({"event":"ready"})" << std::endl;
    while (!stopped) {
        check(bus.value().cycle(Milliseconds{3}));
        const bool active = control.state().projection == ipc::ProjectionState::projecting;
        if (projection && (!active || selected != control.selected_session())) {
            projection.reset();
            sound = nullptr;
            check(broker.release_connection(&video.value()));
            margins.end();
            policy.active_transport.reset();
        }
        if (active && !projection) {
            selected = control.selected_session();
            projection.emplace(managed ? &audio : nullptr);
            sound = managed ? &*projection->managed_audio : nullptr;
        }
        audio.poll(Clock::now());
        broker.poll(video.value());
        // Match --require-video-consumer. Admission latches for this worker:
        // losing the display after negotiation must not interrupt music.
        if (projection && !projection->negotiated &&
            (managed || broker.has_connection() || control.screen_generation() != 0)) {
            projection->negotiate(margins, input.value());
            policy.active_transport = ipc::ProjectionTransport::wired;
        }
        if (managed) {
            for (const auto &line : commands()) {
                const bool up = projection && projection->negotiated;
                if (up && line == "reconnect") {
                    // The link drops. The next turn brings the same phone back.
                    projection.reset();
                    sound = nullptr;
                    check(broker.release_connection(&video.value()));
                    margins.end();
                    policy.active_transport.reset();
                    std::cout << R"({"event":"ok"})" << std::endl;
                } else if (up) {
                    projection->managed_audio->command(line, projection->sink());
                } else {
                    std::cout << R"({"event":"error","reason":"no_session"})" << std::endl;
                }
            }
        }
        aa::wireless_receiver::sync_managed_video_broker(broker, control, active);
        if (projection && projection->negotiated)
            projection->step(control, broker, input.value(), fixture);
        else if (managed)
            control.report_screen_receiver_retired();
    }
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
