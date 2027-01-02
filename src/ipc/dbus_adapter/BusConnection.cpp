// SPDX-License-Identifier: GPL-3.0-or-later
#include "BusConnection.hpp"

#include "BusIo.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

namespace aa::ipc::dbus_adapter {

namespace {

constexpr std::size_t kMaxLineBytes = 512;

struct Endpoint final {
    std::string key;
    std::string value;
    std::string guid;
};

[[nodiscard]] bool hex_guid(std::string_view guid) noexcept {
    return guid.size() == 32 && std::all_of(guid.begin(), guid.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

// First unix: transport of a DBUS_SESSION_BUS_ADDRESS value. Its first
// path/abstract key names the socket; an optional guid= key pins the server.
[[nodiscard]] bool session_address(std::string_view address, Endpoint& endpoint) {
    const std::size_t semi = address.find(';');
    const std::string_view first = address.substr(0, semi);
    if (first.compare(0, 5, "unix:") != 0) {
        return false;
    }
    std::string_view rest = first.substr(5);
    bool guid_seen = false;
    while (!rest.empty()) {
        const std::size_t comma = rest.find(',');
        const std::string_view item = rest.substr(0, comma);
        const std::size_t equal = item.find('=');
        if (equal != std::string_view::npos) {
            const auto item_key = item.substr(0, equal);
            const auto item_value = item.substr(equal + 1);
            if ((item_key == "path" || item_key == "abstract") && endpoint.key.empty()) {
                if (item_value.empty()) {
                    return false;
                }
                endpoint.key = std::string{item_key};
                endpoint.value = std::string{item_value};
            } else if (item_key == "guid") {
                // A malformed or repeated pin is ambiguous: refuse, never ignore it.
                if (guid_seen || !hex_guid(item_value)) {
                    return false;
                }
                guid_seen = true;
                endpoint.guid = std::string{item_value};
            }
        }
        if (comma == std::string_view::npos) {
            break;
        }
        rest = rest.substr(comma + 1);
    }
    return !endpoint.key.empty();
}

} // namespace

void BusConnection::reset_inbound() noexcept {
    { const core::SecretScope wipe_bytes{inbound_.bytes, sensitive_receive_}; }
    inbound_ = Inbound{};
}

void BusConnection::close_connection() noexcept {
    reset_inbound();
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

BusConnection::~BusConnection() { close_connection(); }

BusConnection::BusConnection(BusConnection&& other) noexcept
    : fd_(other.fd_), next_serial_(other.next_serial_), dropped_messages_(other.dropped_messages_),
      unique_name_(std::move(other.unique_name_)), deadline_(other.deadline_),
      sensitive_receive_(other.sensitive_receive_), descriptors_(other.descriptors_),
      inbound_(std::exchange(other.inbound_, Inbound{})) {
    other.fd_ = -1;
}

BusConnection& BusConnection::operator=(BusConnection&& other) noexcept {
    if (this != &other) {
        close_connection();
        fd_ = other.fd_;
        next_serial_ = other.next_serial_;
        dropped_messages_ = other.dropped_messages_;
        unique_name_ = std::move(other.unique_name_);
        deadline_ = other.deadline_;
        sensitive_receive_ = other.sensitive_receive_;
        descriptors_ = other.descriptors_;
        inbound_ = std::exchange(other.inbound_, Inbound{});
        other.fd_ = -1;
    }
    return *this;
}

core::Result<ParsedMessage> BusConnection::read_message(bool sensitive) {
    sensitive_receive_ = sensitive_receive_ || sensitive;
    auto message = next_message(true);
    if (!message.has_value()) {
        return message.error();
    }
    return std::move(*message.value());
}

std::chrono::steady_clock::time_point BusConnection::stall_deadline() const noexcept {
    return inbound_.last_progress + std::chrono::milliseconds(bus_io::kIoTimeoutMs);
}

core::Result<std::optional<ParsedMessage>> BusConnection::try_read_message() {
    return next_message(false);
}

core::Result<std::optional<ParsedMessage>> BusConnection::next_message(bool blocking) {
    const auto until = deadline_.value_or(bus_io::deadline());
    std::size_t budget = kMaxMessageBytes; // non-blocking reads only
    auto* const descriptor = descriptors_ ? &inbound_.descriptor : nullptr;
    // Reads into out; `got` is the byte count consumed even on failure.
    const auto receive = [&](std::span<std::uint8_t> out, std::size_t& got) -> core::Result<void> {
        if (blocking) {
            return bus_io::read_full(fd_, out, until, &got, descriptor);
        }
        const auto received =
            bus_io::read_available(fd_, out.first(std::min(out.size(), budget)), got, descriptor);
        budget -= got;
        if (got != 0) {
            inbound_.last_progress = std::chrono::steady_clock::now();
        }
        return received;
    };
    const auto incomplete = [&]() -> core::Result<std::optional<ParsedMessage>> {
        if (frame_pending() && std::chrono::steady_clock::now() - inbound_.last_progress >=
                                   std::chrono::milliseconds(bus_io::kIoTimeoutMs)) {
            close_connection();
            return Error{ErrorCode::transport_io};
        }
        return std::optional<ParsedMessage>{};
    };

    if (!inbound_.framed) {
        std::size_t got = 0;
        const auto got_head = receive(std::span{inbound_.head}.subspan(inbound_.head_filled), got);
        inbound_.head_filled += got;
        if (!got_head.has_value()) {
            // An idle timeout has not consumed anything and the next frame remains
            // intact. A partial fixed header, however, has no recoverable boundary.
            if (frame_pending() || got_head.error().code() == ErrorCode::transport_closed) {
                close_connection();
            }
            return got_head.error();
        }
        if (inbound_.head_filled < inbound_.head.size()) {
            return incomplete();
        }
        const auto frame = inspect_frame(inbound_.head);
        if (!frame.has_value()) {
            // Without a trustworthy declared size, closing is the only safe way
            // to prevent every later read from starting mid-message.
            close_connection();
            return frame.error();
        }
        inbound_.framed = true;
        const std::size_t total = frame.value().total_bytes;
        // Dropping big-endian frames is the smaller safe change: framing uses
        // their byte order, while the strict value parser remains little-only.
        inbound_.dropping = total > kMaxMessageBytes || !frame.value().little_endian;
        if (inbound_.dropping) {
            inbound_.drain_remaining = total - inbound_.head.size();
        } else {
            inbound_.bytes.resize(total);
            std::copy(inbound_.head.begin(), inbound_.head.end(), inbound_.bytes.begin());
            inbound_.filled = inbound_.head.size();
        }
    }
    if (inbound_.dropping) {
        std::array<std::uint8_t, 4096> discarded{};
        const core::SecretScope wipe_discarded{discarded, sensitive_receive_};
        while (inbound_.drain_remaining > 0) {
            const std::size_t chunk = std::min(inbound_.drain_remaining, discarded.size());
            std::size_t got = 0;
            const auto drained = receive(std::span<std::uint8_t>{discarded}.first(chunk), got);
            if (!drained.has_value()) {
                // A timeout/EOF during draining still leaves the stream
                // mid-frame, so this connection must not be reused.
                close_connection();
                return drained.error();
            }
            inbound_.drain_remaining -= got;
            if (got < chunk) {
                return incomplete();
            }
        }
        reset_inbound();
        ++dropped_messages_;
        return Error{ErrorCode::transport_message_dropped};
    }
    std::size_t got = 0;
    const auto got_rest =
        receive(std::span<std::uint8_t>{inbound_.bytes}.subspan(inbound_.filled), got);
    inbound_.filled += got;
    if (!got_rest.has_value()) {
        close_connection();
        return got_rest.error();
    }
    if (inbound_.filled < inbound_.bytes.size()) {
        return incomplete();
    }
    auto parsed = parse_message(inbound_.bytes);
    if (parsed.has_value()) parsed.value().descriptor = inbound_.descriptor;
    reset_inbound();
    if (!parsed.has_value()) {
        return parsed.error();
    }
    return std::optional<ParsedMessage>{std::move(parsed.value())};
}

core::Result<std::string> BusConnection::read_line() {
    std::string line;
    const auto until = deadline_.value_or(bus_io::deadline());
    while (line.size() < kMaxLineBytes) {
        std::array<std::uint8_t, 1> byte{};
        const auto got = bus_io::read_full(fd_, byte, until);
        if (!got.has_value()) {
            return got.error();
        }
        line.push_back(static_cast<char>(byte[0]));
        if (line.size() >= 2 && line[line.size() - 2] == '\r' && line.back() == '\n') {
            line.resize(line.size() - 2);
            return line;
        }
    }
    return Error{ErrorCode::transport_malformed_frame};
}

core::Result<void> BusConnection::authenticate(std::string_view expected_guid, bool descriptors) {
    const std::string uid = std::to_string(::getuid());
    std::string hex;
    hex.reserve(uid.size() * 2);
    constexpr char kHex[] = "0123456789abcdef";
    for (const char digit : uid) {
        hex.push_back(kHex[(static_cast<unsigned char>(digit) >> 4U) & 0x0FU]);
        hex.push_back(kHex[static_cast<unsigned char>(digit) & 0x0FU]);
    }
    std::string auth;
    auth.push_back('\0');
    auth += "AUTH EXTERNAL ";
    auth += hex;
    auth += "\r\n";
    const auto sent = bus_io::write_full(
        fd_, std::span<const std::uint8_t>{
                 reinterpret_cast<const std::uint8_t*>(auth.data()), auth.size()}, deadline_.value_or(bus_io::deadline()));
    if (!sent.has_value()) {
        return sent.error();
    }
    const auto line = read_line();
    if (!line.has_value()) {
        return line.error();
    }
    if (line.value().compare(0, 3, "OK ") != 0) {
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    // The server GUID must be well formed and, when the address pins one,
    // the same server: otherwise BEGIN (and so Hello or any RPC) is never sent.
    const std::string_view guid = std::string_view{line.value()}.substr(3);
    if (!hex_guid(guid) || (!expected_guid.empty() && guid != expected_guid)) {
        close_connection();
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    if (descriptors) {
        const std::string negotiate = "NEGOTIATE_UNIX_FD\r\n";
        const auto asked = bus_io::write_full(
            fd_, std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(negotiate.data()),
                                               negotiate.size()}, deadline_.value_or(bus_io::deadline()));
        if (!asked) return asked.error();
        const auto agreed = read_line();
        if (!agreed) return agreed.error();
        if (agreed.value() != "AGREE_UNIX_FD") return Error{ErrorCode::transport_unavailable};
        descriptors_ = true;
    }
    const std::string begin = "BEGIN\r\n";
    return bus_io::write_full(
        fd_, std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(begin.data()),
                                           begin.size()}, deadline_.value_or(bus_io::deadline()));
}

core::Result<BusConnection> BusConnection::connect_session(bool descriptors) {
    const char* environment = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    if (environment == nullptr) {
        return Error{ErrorCode::transport_unavailable};
    }
    return connect_private(environment, BusOwner::root_or_self(), descriptors);
}

core::Result<BusConnection> BusConnection::connect_system() {
    return connect_private("unix:path=/run/dbus/system_bus_socket", BusOwner::root());
}

core::Result<BusConnection> BusConnection::connect_private(std::string_view bus_address, BusOwner owner,
                                                           bool descriptors) {
    const auto until = bus_io::deadline();
    Endpoint endpoint;
    if (!session_address(bus_address, endpoint)) {
        return Error{ErrorCode::transport_unavailable};
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    socklen_t length = 0;
    if (endpoint.key == "path") {
        if (endpoint.value.size() >= sizeof(address.sun_path)) {
            return Error{ErrorCode::transport_unavailable};
        }
        std::memcpy(address.sun_path, endpoint.value.c_str(), endpoint.value.size() + 1);
        length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + endpoint.value.size() + 1);
    } else {
        if (endpoint.value.size() + 1 >= sizeof(address.sun_path)) {
            return Error{ErrorCode::transport_unavailable};
        }
        address.sun_path[0] = '\0';
        std::memcpy(address.sun_path + 1, endpoint.value.data(), endpoint.value.size());
        length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + endpoint.value.size());
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return Error{ErrorCode::transport_io};
    }
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), length) != 0) {
        ::pollfd poller{fd, POLLOUT, 0};
        int error{};
        socklen_t size = sizeof(error);
        if (errno != EINPROGRESS || ::poll(&poller, 1, bus_io::remaining(until)) <= 0 ||
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) {
            ::close(fd);
            return Error{ErrorCode::transport_unavailable};
        }
    }
    // Authenticate the bus socket itself before sending anything: the kernel
    // reports who created the listening end, which a spoofed endpoint cannot
    // forge. Helper-UID checks over the bus would otherwise trust the liar.
    ucred peer{};
    socklen_t peer_size = sizeof(peer);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_size) != 0 || peer_size != sizeof(peer) ||
        !owner.admits(static_cast<std::uint32_t>(peer.uid))) {
        ::close(fd);
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    BusConnection connection;
    connection.fd_ = fd;
    connection.deadline(until);
    const auto auth = connection.authenticate(endpoint.guid, descriptors);
    if (!auth.has_value()) {
        return auth.error();
    }
    MessageWriter hello;
    const auto reply = connection.call("Hello", "", hello);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{ErrorCode::transport_unavailable};
    }
    auto name = reply_string(reply.value());
    if (!name.has_value()) {
        return name.error();
    }
    if (reply.value().destination != name.value()) {
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    connection.unique_name_ = BusName{name.value()};
    connection.clear_deadline();
    return connection;
}

} // namespace aa::ipc::dbus_adapter
