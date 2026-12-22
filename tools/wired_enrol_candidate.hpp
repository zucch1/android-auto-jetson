// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Managed wired approval (#455): the enrolment probe worker hands the identity
// admission refused to its supervisor over the private fd 3 SEQPACKET channel.
// The record carries raw wired identity material, so it never leaves these two
// processes: it is not logged, not put on the bus and not written anywhere.
//
// Wire form: "aa-enrol-candidate-v1" then the seven WiredIdentity fields in
// declaration order, each lower-case hex, separated by '\n'. One datagram.

#include <aa/trust/Identity.hpp>

#include <array>
#include <cerrno>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <vector>

namespace aa::tools {

inline constexpr std::string_view kEnrolCandidateTag = "aa-enrol-candidate-v1";
// Seven fields of at most kMaxIdentityFieldBytes, hex-encoded, plus separators.
inline constexpr std::size_t kEnrolCandidateMax =
    kEnrolCandidateTag.size() + 7 * (2 * trust::kMaxIdentityFieldBytes + 1);

inline std::string encode_enrol_candidate(const trust::WiredIdentity& identity) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out{kEnrolCandidateTag};
    for (const auto* field : {&identity.usb_vendor_id, &identity.usb_product_id, &identity.usb_serial,
                              &identity.aoa_manufacturer, &identity.aoa_model, &identity.aoa_serial,
                              &identity.port_context}) {
        out += '\n';
        for (const auto byte : *field) {
            const auto value = static_cast<unsigned char>(byte);
            out += kHex[value >> 4U];
            out += kHex[value & 0x0FU];
        }
    }
    return out;
}

inline std::optional<trust::WiredIdentity> decode_enrol_candidate(std::string_view record) {
    if (!record.starts_with(kEnrolCandidateTag)) return std::nullopt;
    record.remove_prefix(kEnrolCandidateTag.size());
    std::vector<std::string> fields;
    while (!record.empty()) {
        if (record.front() != '\n' || fields.size() == 7) return std::nullopt;
        record.remove_prefix(1);
        const auto end = record.find('\n');
        const auto hex = record.substr(0, end);
        record.remove_prefix(hex.size());
        if (hex.size() % 2 != 0 || hex.size() / 2 > trust::kMaxIdentityFieldBytes) return std::nullopt;
        std::string field;
        for (std::size_t i = 0; i < hex.size(); i += 2) {
            const auto nibble = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                return -1;
            };
            const int high = nibble(hex[i]);
            const int low = nibble(hex[i + 1]);
            if (high < 0 || low < 0) return std::nullopt;
            field += static_cast<char>((high << 4) | low);
        }
        fields.push_back(std::move(field));
    }
    if (fields.size() != 7) return std::nullopt;
    return trust::WiredIdentity{fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], fields[6]};
}

inline bool send_enrol_candidate(int fd, const trust::WiredIdentity& identity) {
    const auto record = encode_enrol_candidate(identity);
    ssize_t sent;
    do {
        sent = ::send(fd, record.data(), record.size(), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    return sent == static_cast<ssize_t>(record.size());
}

// Non-blocking. nullopt when nothing (or nothing valid) is queued.
inline std::optional<trust::WiredIdentity> receive_enrol_candidate(int fd) {
    std::string buffer(kEnrolCandidateMax, '\0');
    ssize_t received;
    do {
        received = ::recv(fd, buffer.data(), buffer.size(), MSG_DONTWAIT | MSG_TRUNC);
    } while (received < 0 && errno == EINTR);
    if (received <= 0 || static_cast<std::size_t>(received) > buffer.size()) return std::nullopt;
    buffer.resize(static_cast<std::size_t>(received));
    return decode_enrol_candidate(buffer);
}

} // namespace aa::tools
