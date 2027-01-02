// SPDX-License-Identifier: GPL-3.0-or-later
// Test-only resource grantor tool (docs/resource-handoff.md §7, row 3, #269).
// Exercises org.custom.AndroidAutoReceiver1 1.32.0 grant methods over the
// session D-Bus without installing into production packaging.
#include <aa/ipc/ControlBusClient.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

volatile std::sig_atomic_t g_stop = 0;
int g_signal_write_fd = -1;

void on_signal(int) {
    g_stop = 1;
    if (g_signal_write_fd >= 0) {
        const char byte = 1;
        const ssize_t ignored = ::write(g_signal_write_fd, &byte, 1);
        (void)ignored;
    }
}

bool read_line_interruptible(int stdin_fd, int sig_read_fd, std::string& buffer,
                             std::string& line_out) {
    for (;;) {
        const auto nl = buffer.find('\n');
        if (nl != std::string::npos) {
            line_out = buffer.substr(0, nl);
            if (!line_out.empty() && line_out.back() == '\r') {
                line_out.pop_back();
            }
            buffer.erase(0, nl + 1);
            return true;
        }
        if (g_stop) {
            return false;
        }
        ::pollfd fds[2]{
            {stdin_fd, POLLIN, 0},
            {sig_read_fd, POLLIN, 0},
        };
        const int ready = ::poll(fds, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (g_stop || (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            return false;
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char chunk[512];
            const ssize_t n = ::read(stdin_fd, chunk, sizeof(chunk));
            if (n > 0) {
                buffer.append(chunk, static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (!buffer.empty()) {
                line_out = std::move(buffer);
                buffer.clear();
                return true;
            }
            return false;
        }
    }
}

constexpr const char* kUsage =
    "usage: aa-test-grantor [--consumer-name NAME] [--input-token-fd N] [--stdin] [--help]\n"
    "  Test-only resource grantor for org.custom.AndroidAutoReceiver1 (1.32.0, #269).\n"
    "  Reads commands from stdin (one per line) and writes ok/err lines to stdout:\n"
    "    caps\n"
    "    resources\n"
    "    attached\n"
    "    start <wired|wireless> <phone_id>\n"
    "    confirm-screen-retired <grant> <attachment>\n"
    "    resume [barrier]\n"
    "    grant <resource> [want_id=0] [replaces=0] [key=val ...]\n"
    "    refuse <resource> <want_id> <reason>\n"
    "    revoke <resource> <grant> <deadline_ms> <reason>\n"
    "    get-grant <resource> <grant>\n"
    "    release-all <deadline_ms> <reason>\n"
    "    wait-signal [timeout_ms=1000]\n"
    "    unregister\n"
    "    register\n"
    "    candidate|yes|no|outcome <request>\n"
    "    adopt|lookup <address> <adapter>\n"
    "    visible yes|no\n"
    "    video | video-path <path> | video-profile <profile>\n"
    "    video-support <path> <cause|->\n"
    "    report-path <projection> <path|-> <cause|->\n"
    "    apply | apply-status\n"
    "    audio-open <grant> <session> <program> [depth_ms=60]\n"
    "      (OpenAudio, then run PROGRAM FD INCARNATION GRANT SESSION MAX_PAYLOAD DEPTH_MS,\n"
    "       as tools/audio-consumer takes them. Its output goes to stderr.)\n"
    "    audio-confirm <grant> <session> <drained|cancelled>\n"
    "    audio-focus <grant> <session> <state> [request] (answer a request, or without one set)\n"
    "    idr (ask the phone for a keyframe)\n"
    "    send-input-token (to the screen process, needs --input-token-fd)\n"
    "    quit\n";

bool parse_u64(std::string_view text, std::uint64_t& out) {
    if (text.empty()) return false;
    std::uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) return false;
    out = value;
    return true;
}

bool parse_u32(std::string_view text, std::uint32_t& out) {
    if (text.empty()) return false;
    std::uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) return false;
    out = value;
    return true;
}

void print_map(std::string_view prefix, const std::map<std::string, std::string>& entries) {
    std::cout << prefix;
    for (const auto& [key, value] : entries) {
        std::cout << ' ' << key << '=' << value;
    }
    std::cout << '\n' << std::flush;
}

void print_error(std::string_view tag, const aa::Error& error) {
    std::cout << "err " << tag << ' ' << aa::to_string(error.code()) << '\n' << std::flush;
}

std::vector<std::string> split_tokens(const std::string& line) {
    std::istringstream input(line);
    std::vector<std::string> tokens;
    std::string token;
    while (input >> token) {
        tokens.push_back(std::move(token));
    }
    return tokens;
}

// The incarnation of the receiver that answers now, or 0.
std::uint64_t current_incarnation(aa::ipc::ControlBusClient& client) {
    const auto caps = client.get_extended_capabilities();
    std::uint64_t value = 0;
    if (!caps) return 0;
    const auto found = caps.value().find("resources.incarnation");
    return found != caps.value().end() && parse_u64(found->second, value) ? value : 0;
}

// Starts the audiod stand-in with the endpoint as its only extra descriptor.
pid_t spawn_audiod(const std::string& program, int endpoint, const std::vector<std::string>& ids) {
    constexpr int kFd = 3;
    std::vector<std::string> words{program, std::to_string(kFd)};
    words.insert(words.end(), ids.begin(), ids.end());
    std::vector<char*> argv;
    for (auto& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    ::posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) return -1;
    pid_t child = -1;
    // dup2 also clears close-on-exec, even onto the same number.
    if (::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) != 0 ||
        ::posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO) != 0 ||
        ::posix_spawn_file_actions_adddup2(&actions, endpoint, kFd) != 0 ||
        ::posix_spawn(&child, program.c_str(), &actions, nullptr, argv.data(), environ) != 0)
        child = -1;
    ::posix_spawn_file_actions_destroy(&actions);
    return child;
}

} // namespace

int main(int argc, char** argv) {
    std::string consumer_name;
    std::uint32_t input_token_fd_option = 0;
    int input_token_fd = -1;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--help" || arg == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        }
        if (arg == "--stdin") {
            continue;
        }
        if (arg == "--consumer-name") {
            if (i + 1 >= argc) {
                std::fputs("aa-test-grantor: --consumer-name requires a value\n", stderr);
                return 2;
            }
            consumer_name = argv[++i];
            continue;
        }
        if (arg == "--input-token-fd" && i + 1 < argc && parse_u32(argv[i + 1], input_token_fd_option) &&
            input_token_fd_option <= 1023) {
            input_token_fd = static_cast<int>(input_token_fd_option);
            ++i;
            continue;
        }
        std::fprintf(stderr, "aa-test-grantor: unknown option: %s\n", argv[i]);
        return 2;
    }

    int sig_pipe[2]{-1, -1};
    if (::pipe2(sig_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        std::fputs("aa-test-grantor: failed to create signal pipe\n", stderr);
        return 1;
    }
    g_signal_write_fd = sig_pipe[1];
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // no SA_RESTART so poll/read wake immediately
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    auto connected = aa::ipc::ControlBusClient::connect(aa::ipc::ControlBusClient::Signals::subscribe, true);
    if (!connected) {
        print_error("connect", connected.error());
        return 1;
    }
    auto& client = connected.value();

    const aa::ipc::BusName reg_name{
        consumer_name.empty() ? std::string{"org.custom.AndroidAutoTestGrantor"} : consumer_name};

    auto caps = client.get_extended_capabilities();
    if (!caps) {
        print_error("capabilities", caps.error());
        return 1;
    }
    const auto mode_it = caps.value().find("resources.mode");
    const auto inc_it = caps.value().find("resources.incarnation");
    if (mode_it == caps.value().end() || mode_it->second != "managed" || inc_it == caps.value().end()) {
        std::cout << "err startup not_managed\n" << std::flush;
        return 1;
    }
    std::uint64_t incarnation = 0;
    if (!parse_u64(inc_it->second, incarnation) || incarnation == 0) {
        std::cout << "err startup invalid_incarnation\n" << std::flush;
        return 1;
    }

    auto reg = client.register_consumer(reg_name);
    if (!reg) {
        print_error("register", reg.error());
        return 1;
    }
    bool registered = true;
    std::uint64_t registered_with = incarnation;
    std::uint64_t registration = reg.value().value;
    std::cout << "ok registered consumer_id=" << reg.value().value << " incarnation=" << incarnation
              << '\n' << std::flush;

    std::string input_buffer;
    std::string line;
    while (!g_stop && read_line_interruptible(STDIN_FILENO, sig_pipe[0], input_buffer, line)) {
        while (::waitpid(-1, nullptr, WNOHANG) > 0) {} // audiods that have ended
        const auto tokens = split_tokens(line);
        if (tokens.empty() || tokens.front().starts_with('#')) {
            continue;
        }
        const std::string_view cmd = tokens[0];
        const auto answer = [&](const auto& result) {
            if (!result) print_error(cmd, result.error());
            else std::cout << "ok " << cmd << std::endl;
        };
        if (tokens.size() == 1 && (cmd == "video" || cmd == "apply-status")) {
            const auto fields = cmd == "video" ? client.get_video_settings() : client.get_apply_status();
            if (!fields) print_error(cmd, fields.error());
            else print_map("ok " + tokens[0], fields.value());
            continue;
        }
        if (tokens.size() == 1 && cmd == "apply") {
            const auto outcome = client.apply_settings_now();
            if (!outcome) print_error(cmd, outcome.error());
            else std::cout << "ok apply outcome=" << outcome.value() << std::endl;
            continue;
        }
        if (tokens.size() == 1 && cmd == "idr") {
            answer(client.request_idr_recovery());
            continue;
        }
        if (tokens.size() == 2 && cmd == "video-path") {
            answer(client.set_video_path(tokens[1]));
            continue;
        }
        if (tokens.size() == 2 && cmd == "video-profile") {
            answer(client.set_video_profile(tokens[1]));
            continue;
        }
        if (tokens.size() == 2 && cmd == "visible" && (tokens[1] == "yes" || tokens[1] == "no")) {
            answer(client.set_screen_visible(tokens[1] == "yes"));
            continue;
        }
        // "-" stands for an empty path or cause.
        const auto word = [&](std::size_t index) {
            return tokens[index] == "-" ? std::string{} : tokens[index];
        };
        if (tokens.size() == 3 && cmd == "video-support") {
            answer(client.report_video_support(tokens[1], word(2)));
            continue;
        }
        std::uint64_t number = 0;
        if (tokens.size() == 4 && cmd == "report-path" && parse_u64(tokens[1], number)) {
            answer(client.report_video_path(number, word(2), word(3), false));
            continue;
        }
        if (tokens.size() == 3 && (cmd == "lookup" || cmd == "adopt")) {
            // The address is an argument only: it is never printed.
            const auto phone = cmd == "lookup" ? client.lookup_phone(tokens[1], tokens[2])
                                               : client.adopt_bonded_phone(tokens[1], tokens[2]);
            if (!phone) print_error(cmd, phone.error());
            else std::cout << "ok " << cmd << " phone_id=" << phone.value().value << std::endl;
            continue;
        }
        if (tokens.size() == 1 && cmd == "send-input-token") {
            // The open token is a secret: it goes to the screen process over
            // its private socket, never to stdout.
            const auto fields = client.get_resources();
            std::uint64_t token = 0;
            const auto open = fields ? fields.value() : std::map<std::string, std::string>{};
            const auto found = open.find("screen.open_token");
            if (!fields) print_error(cmd, fields.error());
            else if (found == open.end() || !parse_u64(found->second, token) || token == 0)
                std::cout << "err send-input-token gate_closed" << std::endl;
            else if (::send(input_token_fd, &token, sizeof(token), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(token))
                std::cout << "err send-input-token socket" << std::endl;
            else std::cout << "ok send-input-token" << std::endl;
            continue;
        }
        if (tokens.size() == 2 && parse_u64(tokens[1], number)) {
            if (cmd == "candidate") {
                const auto candidate = client.pairing_candidate({number});
                if (!candidate) print_error(cmd, candidate.error());
                else print_map("ok candidate", candidate.value());
                continue;
            }
            if (cmd == "yes" || cmd == "no") {
                answer(cmd == "yes" ? client.confirm_phone_pairing({number})
                                    : client.cancel_phone_pairing({number}));
                continue;
            }
            if (cmd == "outcome") {
                const auto outcome = client.pairing_outcome({number});
                if (!outcome) print_error(cmd, outcome.error());
                else std::cout << "ok outcome value=" << outcome.value() << std::endl;
                continue;
            }
        }
        std::uint64_t session = 0;
        if (tokens.size() >= 4 && cmd.starts_with("audio-") && parse_u64(tokens[1], number) &&
            parse_u64(tokens[2], session)) {
            std::uint32_t value = 60;
            std::uint64_t request = 0;
            if (cmd == "audio-confirm" && tokens.size() == 4) {
                answer(client.confirm_audio_retired(incarnation, number, session, tokens[3]));
                continue;
            }
            if (cmd == "audio-focus" && parse_u32(tokens[3], value)) {
                if (tokens.size() == 4) {
                    answer(client.set_audio_focus(incarnation, number, session, value));
                    continue;
                }
                if (tokens.size() == 5 && parse_u64(tokens[4], request)) {
                    answer(client.reply_audio_focus(incarnation, registration, session, number, request, value));
                    continue;
                }
            }
            if (cmd == "audio-open" && (tokens.size() == 4 || (tokens.size() == 5 && parse_u32(tokens[4], value)))) {
                const auto opened = client.open_audio(incarnation, number, session, 3, 8192);
                if (!opened) {
                    print_error(cmd, opened.error());
                    continue;
                }
                const auto& endpoint = opened.value();
                const auto child = spawn_audiod(tokens[3], endpoint.fd.get(),
                                                {std::to_string(incarnation), tokens[1], tokens[2],
                                                 std::to_string(endpoint.max_payload), std::to_string(value)});
                // Our copy closes here. A kept one would hide audiod's death.
                if (child < 0) std::cout << "err audio-open spawn" << std::endl;
                else std::cout << "ok audio-open pid=" << child << std::endl;
                continue;
            }
        }
        if (cmd == "quit") {
            break;
        }
        if (cmd == "caps") {
            auto extended = client.get_extended_capabilities();
            if (!extended) print_error("caps", extended.error());
            else print_map("ok caps", extended.value());
            continue;
        }
        if (cmd == "resources") {
            auto res = client.get_resources();
            if (!res) {
                print_error("resources", res.error());
            } else {
                // The input open token is a secret: show only whether one is set.
                auto shown = res.value();
                if (const auto token = shown.find("screen.open_token"); token != shown.end()) {
                    token->second = token->second == "0" ? "unset" : "set";
                }
                print_map("ok resources", shown);
            }
            continue;
        }
        if (cmd == "attached") {
            const auto phones = client.list_attached_phones();
            if (!phones) print_error("attached", phones.error());
            else {
                for (const auto& row : phones.value()) print_map("ok phone", row);
                std::cout << "ok attached count=" << phones.value().size() << '\n' << std::flush;
            }
            continue;
        }
        if (cmd == "start") {
            std::uint64_t phone = 0;
            if (tokens.size() != 3 || !parse_u64(tokens[2], phone)) {
                std::cout << "err start invalid_args\n" << std::flush;
                continue;
            }
            const auto started = client.start_session(incarnation, tokens[1], {phone});
            if (!started) print_error("start", started.error());
            else std::cout << "ok start\n" << std::flush;
            continue;
        }
        if (cmd == "confirm-screen-retired") {
            std::uint64_t number = 0;
            std::uint64_t attachment = 0;
            if (tokens.size() != 3 || !parse_u64(tokens[1], number) || !parse_u64(tokens[2], attachment)) {
                std::cout << "err confirm-screen-retired invalid_args\n" << std::flush;
                continue;
            }
            const auto confirmed = client.confirm_screen_retired(incarnation, number, attachment);
            if (!confirmed) print_error("confirm-screen-retired", confirmed.error());
            else std::cout << "ok confirm-screen-retired grant=" << number << " attachment=" << attachment << '\n' << std::flush;
            continue;
        }
        if (cmd == "resume") {
            std::uint64_t barrier = 0;
            if (tokens.size() >= 2) {
                if (!parse_u64(tokens[1], barrier)) {
                    std::cout << "err resume invalid_args\n" << std::flush;
                    continue;
                }
            } else {
                auto res = client.get_resources();
                if (!res) {
                    print_error("resume", res.error());
                    continue;
                }
                const auto it = res.value().find("barrier");
                if (it == res.value().end() || !parse_u64(it->second, barrier)) {
                    std::cout << "err resume missing_barrier\n" << std::flush;
                    continue;
                }
            }
            auto ok = client.resume_grants(incarnation, barrier);
            if (!ok) print_error("resume", ok.error());
            else std::cout << "ok resume barrier=" << barrier << '\n' << std::flush;
            continue;
        }
        if (cmd == "grant") {
            if (tokens.size() < 2) {
                std::cout << "err grant invalid_args\n" << std::flush;
                continue;
            }
            const std::string& resource = tokens[1];
            std::uint64_t want_id = 0;
            std::uint64_t replaces = 0;
            if (tokens.size() >= 3 && !parse_u64(tokens[2], want_id)) {
                std::cout << "err grant invalid_args\n" << std::flush;
                continue;
            }
            if (tokens.size() >= 4 && !parse_u64(tokens[3], replaces)) {
                std::cout << "err grant invalid_args\n" << std::flush;
                continue;
            }
            std::map<std::string, std::string> terms;
            bool bad_term = false;
            for (std::size_t idx = 4; idx < tokens.size(); ++idx) {
                const auto eq = tokens[idx].find('=');
                if (eq == std::string::npos || eq == 0) {
                    bad_term = true;
                    break;
                }
                terms.emplace(tokens[idx].substr(0, eq), tokens[idx].substr(eq + 1));
            }
            if (bad_term) {
                std::cout << "err grant invalid_args\n" << std::flush;
                continue;
            }
            auto number = client.grant_resource(incarnation, resource, want_id, replaces, terms);
            if (!number) print_error("grant", number.error());
            else std::cout << "ok grant resource=" << resource << " grant=" << number.value() << '\n' << std::flush;
            continue;
        }
        if (cmd == "refuse") {
            std::uint64_t want_id = 0;
            if (tokens.size() != 4 || !parse_u64(tokens[2], want_id)) {
                std::cout << "err refuse invalid_args\n" << std::flush;
                continue;
            }
            auto ok = client.refuse_resource(incarnation, tokens[1], want_id, tokens[3]);
            if (!ok) print_error("refuse", ok.error());
            else std::cout << "ok refuse resource=" << tokens[1] << '\n' << std::flush;
            continue;
        }
        if (cmd == "revoke") {
            std::uint64_t number = 0;
            std::uint32_t deadline_ms = 0;
            if (tokens.size() != 5 || !parse_u64(tokens[2], number) ||
                !parse_u32(tokens[3], deadline_ms)) {
                std::cout << "err revoke invalid_args\n" << std::flush;
                continue;
            }
            auto status = client.revoke_resource(incarnation, tokens[1], number, deadline_ms,
                                                 tokens[4]);
            if (!status) print_error("revoke", status.error());
            else print_map("ok revoke", status.value());
            continue;
        }
        if (cmd == "get-grant") {
            std::uint64_t number = 0;
            if (tokens.size() != 3 || !parse_u64(tokens[2], number)) {
                std::cout << "err get-grant invalid_args\n" << std::flush;
                continue;
            }
            auto status = client.get_grant(incarnation, tokens[1], number);
            if (!status) print_error("get-grant", status.error());
            else {
                // One word per field: a stream's line has spaces.
                for (auto& [key, value] : status.value())
                    if (key.starts_with("stream.")) std::replace(value.begin(), value.end(), ' ', ';');
                print_map("ok get-grant", status.value());
            }
            continue;
        }
        if (cmd == "release-all") {
            std::uint32_t deadline_ms = 0;
            if (tokens.size() != 3 || !parse_u32(tokens[1], deadline_ms)) {
                std::cout << "err release-all invalid_args\n" << std::flush;
                continue;
            }
            auto status = client.release_all(incarnation, deadline_ms, tokens[2]);
            if (!status) print_error("release-all", status.error());
            else print_map("ok release-all", status.value());
            continue;
        }
        if (cmd == "wait-signal") {
            std::uint32_t timeout_ms = 1000;
            if (tokens.size() >= 2 && !parse_u32(tokens[1], timeout_ms)) {
                std::cout << "err wait-signal invalid_args\n" << std::flush;
                continue;
            }
            auto sig = client.wait_signal(aa::core::Milliseconds{timeout_ms});
            if (!sig) {
                print_error("wait-signal", sig.error());
            } else if (sig.value().member == "PairingRequest" || sig.value().member == "PairingCompleted") {
                std::cout << "ok signal member=" << sig.value().member << " request="
                          << sig.value().request.value << " outcome="
                          << (sig.value().outcome.empty() ? "none" : sig.value().outcome) << std::endl;
            } else if (sig.value().member == "StateChanged") {
                std::cout << "ok signal member=StateChanged projection="
                          << (sig.value().projection == aa::ipc::ProjectionState::projecting ? "projecting" : "stopped")
                          << std::endl;
            } else if (sig.value().member == "ResourceChanged") {
                std::cout << "ok signal member=ResourceChanged incarnation=" << sig.value().incarnation
                          << " registration=" << sig.value().registration.value
                          << " resource=" << sig.value().resource
                          << " grant=" << sig.value().grant_number
                          << " state=" << sig.value().resource_state
                          << " reason=" << sig.value().reason << '\n' << std::flush;
            } else if (sig.value().member == "AudioStateChanged") {
                std::cout << "ok signal member=AudioStateChanged session=" << sig.value().session
                          << " grant=" << sig.value().grant_number << " state=" << sig.value().resource_state
                          << " cause=" << sig.value().reason << std::endl;
            } else if (sig.value().member == "AudioFocusRequested") {
                std::cout << "ok signal member=AudioFocusRequested session=" << sig.value().session
                          << " grant=" << sig.value().grant_number << " request=" << sig.value().focus_request
                          << " type=" << sig.value().focus_type << std::endl;
            } else {
                std::cout << "ok signal member=" << sig.value().member;
                if (sig.value().member == "DiagnosticEvent") std::cout << " name=" << sig.value().event;
                std::cout << '\n' << std::flush;
            }
            continue;
        }
        if (cmd == "unregister") {
            auto ok = client.unregister_consumer();
            if (!ok) {
                print_error("unregister", ok.error());
            } else {
                registered = false;
                std::cout << "ok unregister\n" << std::flush;
            }
            continue;
        }
        if (cmd == "register") {
            // The client still tracks its registration with a receiver that has
            // since restarted, so, as a real consumer does, begin again on a new
            // connection. `incarnation` stays the old one: the checks send late
            // calls with it.
            bool reconnected = false;
            if (registered) {
                auto fresh = aa::ipc::ControlBusClient::connect(aa::ipc::ControlBusClient::Signals::subscribe, true);
                if (!fresh) {
                    print_error("register", fresh.error());
                    continue;
                }
                const auto now = current_incarnation(fresh.value());
                if (now != 0 && now != registered_with) {
                    client = std::move(fresh.value());
                    registered = false;
                    registered_with = now;
                    reconnected = true;
                }
            }
            auto again = client.register_consumer(reg_name);
            // The bus may need a moment to notice that the old connection let go of the name.
            for (int tries = 0; reconnected && tries < 100 && !again &&
                                again.error().code() == aa::ErrorCode::transport_unavailable; ++tries) {
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
                again = client.register_consumer(reg_name);
            }
            if (!again) {
                print_error("register", again.error());
            } else {
                registered = true;
                registration = again.value().value;
                std::cout << "ok register consumer_id=" << again.value().value << '\n' << std::flush;
            }
            continue;
        }
        std::cout << "err unknown_command " << cmd << '\n' << std::flush;
    }

    if (registered) {
        static_cast<void>(client.unregister_consumer());
    }
    g_signal_write_fd = -1;
    ::close(sig_pipe[0]);
    ::close(sig_pipe[1]);
    return 0;
}
