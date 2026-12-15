// SPDX-License-Identifier: GPL-3.0-or-later
#include "ManagedPeers.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <random>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace aa::helper::bluez_adapter {
namespace {
struct Fd {
    int value;
    ~Fd() { if (value >= 0) ::close(value); }
};
bool address_valid(const std::string& s) {
    if (s.size() != 17) return false;
    for (std::size_t i = 0; i < s.size(); ++i)
        if (i % 3 == 2 ? s[i] != ':' : std::string_view{"0123456789ABCDEF"}.find(s[i]) == std::string_view::npos) return false;
    return true;
}
int directory(const std::string& path, std::uint32_t owner) {
    if (path.size() < 2 || path.front() != '/' || path.back() == '/') return -1;
    Fd fd{::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    std::istringstream parts{path.substr(1)};
    std::string part;
    while (std::getline(parts, part, '/')) {
        if (part.empty() || part == "." || part == "..") return -1;
        Fd next{::openat(fd.value, part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
        struct stat st{};
        if (next.value < 0 || ::fstat(next.value, &st) || (st.st_uid != 0 && st.st_uid != owner)) return -1;
        // Sticky root-owned ancestors permit host fixtures under /tmp or /dev/shm.
        // The final state directory must always be private to its owner.
        if (parts.eof() ? (st.st_uid != owner || (st.st_mode & 0777) != 0700) :
            ((st.st_mode & 0022) && !(st.st_uid == 0 && (st.st_mode & S_ISVTX)))) return -1;
        ::close(fd.value); fd.value = next.value; next.value = -1;
    }
    const int result = fd.value; fd.value = -1; return result;
}
constexpr std::size_t kLimit = 256;
// Unpredictable staging name: a pre-placed or stale file can neither intercept
// the write (O_EXCL) nor block later admissions.
std::string staging_name(const std::string& file) {
    static constexpr char hex[] = "0123456789abcdef";
    std::random_device device;
    std::string result = "." + file + "-";
    for (int draw = 0; draw < 4; ++draw) {
        const auto value = static_cast<std::uint32_t>(device()) & 0xFFFFU;
        for (int shift = 12; shift >= 0; shift -= 4) result.push_back(hex[(value >> shift) & 0xFU]);
    }
    return result;
}
int fsync_retry(int fd) {
    int status;
    while ((status = ::fsync(fd)) != 0 && errno == EINTR) {}
    return status;
}
bool write_all(int fd, const std::string& data) {
    std::size_t done = 0;
    while (done < data.size()) {
        const auto put = ::write(fd, data.data() + done, data.size() - done);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return false;
        done += static_cast<std::size_t>(put);
    }
    return true;
}
}
ManagedPeers::ManagedPeers(std::string path, std::uint32_t owner, std::string file)
    : directory_(std::move(path)), file_(std::move(file)), owner_(owner) {
    const auto reject = [this](const char* why) { reason_ = why; };
    Fd dir{directory(directory_, owner_)};
    if (dir.value < 0) { reject("state directory is missing, not private to its owner, or reached through a symlink"); return; }
    Fd input{::openat(dir.value, file_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (input.value < 0) {
        if (errno == ENOENT) { valid_ = true; return; }
        { reject("state file cannot be opened (symlink or unreadable)"); return; }
    }
    struct stat st{};
    if (::fstat(input.value, &st) || !S_ISREG(st.st_mode) || st.st_uid != owner_ ||
        (st.st_mode & 07777) != 0600 || st.st_nlink != 1)
        { reject("state file is not a single-link regular 0600 file owned by the helper user"); return; }
    if (st.st_size < 3 || st.st_size > 9220) { reject("state file has an invalid size"); return; }
    std::array<char, 9221> buffer{};
    ssize_t n;
    do { n = ::read(input.value, buffer.data(), buffer.size()); } while (n < 0 && errno == EINTR);
    if (n != st.st_size) { reject("state file could not be read completely"); return; }
    const std::string text{buffer.data(), static_cast<std::size_t>(n)};
    if (!text.starts_with("v1\n") || text.back() != '\n') { reject("state file has an unknown version or a truncated record"); return; }
    std::vector<PeerIdentity> parsed;
    for (std::size_t offset = 3; offset < text.size(); offset += 36) {
        if (offset + 36 > text.size() || text[offset + 17] != ' ' || text[offset + 35] != '\n' || parsed.size() >= kLimit)
            { reject("state file has a malformed or excess record"); return; }
        PeerIdentity peer{text.substr(offset, 17), text.substr(offset + 18, 17)};
        if (!address_valid(peer.address) || !address_valid(peer.adapter) || std::find(parsed.begin(), parsed.end(), peer) != parsed.end())
            { reject("state file has an invalid or duplicate address"); return; }
        parsed.push_back(std::move(peer));
    }
    peers_ = std::move(parsed);
    valid_ = true;
    if (!sync_directory(dir.value)) admitted_ = 0;
}
// Revocation authority: the loaded list plus every entry already renamed into
// place. It never depends on whether a later write or directory sync succeeds.
bool ManagedPeers::contains(const PeerIdentity& peer) const {
    return valid_ && std::find(peers_.begin(), peers_.end(), peer) != peers_.end();
}
// Reconnect and admission authority: entries backed by a confirmed directory
// fsync (both newly remembered entries and entries reloaded on startup).
bool ManagedPeers::admitted(const PeerIdentity& peer) const {
    if (!valid_) return false;
    const auto count = static_cast<std::vector<PeerIdentity>::difference_type>(std::min(admitted_, peers_.size()));
    const auto end = std::next(peers_.begin(), count);
    return std::find(peers_.begin(), end, peer) != end;
}
bool ManagedPeers::sync_directory(int dir_fd) {
    if (fsync_retry(dir_fd)) {
        durable_ = false;
        return false;
    }
    durable_ = true;
    admitted_ = peers_.size();
    return true;
}
bool ManagedPeers::confirm_durable() {
    if (!valid_) return false;
    if (durable_) return true;
    Fd dir{directory(directory_, owner_)};
    return dir.value >= 0 && sync_directory(dir.value);
}
// Stages the complete replacement list and renames it into place. True once the rename happened
// (the new list is then the state on disk; the caller still owes a directory sync). Until the
// rename any failure leaves the old file authoritative (staging discarded) and returns false.
bool ManagedPeers::replace(int directory_fd, const std::vector<PeerIdentity>& next) {
    std::string data{"v1\n"};
    for (const auto& saved : next) data += saved.address + " " + saved.adapter + "\n";
    const auto temp = staging_name(file_);
    // Exclusive staging never follows or truncates a foreign/stale file.
    Fd out{::openat(directory_fd, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)};
    if (out.value < 0) return false;                       // nothing written
    const auto abandon = [&] { (void)::unlinkat(directory_fd, temp.c_str(), 0); return false; };
    if (::fchmod(out.value, 0600) || !write_all(out.value, data) || fsync_retry(out.value)) return abandon();
    const int closing = out.value; out.value = -1;
    if (::close(closing)) return abandon();
    int renamed;
    do { renamed = ::renameat(directory_fd, temp.c_str(), directory_fd, file_.c_str()); } while (renamed && errno == EINTR);
    if (renamed) return abandon();
    return true;
}
// Admission: true only when the entry is on disk AND its directory entry is
// durable. Every failure refuses this admission only; revocable() is unaffected.
bool ManagedPeers::remember(const PeerIdentity& peer, bool evict_oldest) {
    if (!valid_ || !address_valid(peer.address) || !address_valid(peer.adapter)) return false;
    const bool known = contains(peer);
    if (known && durable_) return true;
    if (!known && peers_.size() >= kLimit && !evict_oldest) return false;
    Fd dir{directory(directory_, owner_)};
    if (dir.value < 0) return false;                       // nothing written
    if (!durable_) {                                       // renamed earlier, directory sync unconfirmed
        if (!sync_directory(dir.value)) return false;
        if (known) return true;
    }
    auto next = peers_;
    const bool evict = next.size() >= kLimit;
    if (evict) next.erase(next.begin());
    next.push_back(peer);
    if (!replace(dir.value, next)) return false;
    // Past the rename the entry IS the state on disk and cannot roll back, so it
    // counts for revocation even when the directory sync cannot be confirmed,
    // while remaining unadmitted until a directory fsync succeeds.
    peers_ = std::move(next);
    if (evict && admitted_) --admitted_;                   // the durable prefix lost its oldest entry
    return sync_directory(dir.value);                      // refuse this admission; retried next time
}
// Removes an entry from a list that is not revocation authority. True only when the removal is
// durable: absent with the directory sync confirmed, or rewritten, renamed and synced.
bool ManagedPeers::forget(const PeerIdentity& peer) {
    if (!valid_) return false;
    Fd dir{directory(directory_, owner_)};
    const auto at = std::find(peers_.begin(), peers_.end(), peer);
    if (at == peers_.end()) {
        // Already gone from the list; "gone" is only durable once the rename that removed it is.
        if (durable_) return true;
        return dir.value >= 0 && sync_directory(dir.value);
    }
    if (dir.value < 0) return false;
    auto next = peers_;
    const auto index = static_cast<std::size_t>(at - peers_.begin());
    next.erase(next.begin() + static_cast<std::ptrdiff_t>(index));
    if (!replace(dir.value, next)) return false;
    peers_ = std::move(next);
    if (index < admitted_) --admitted_;                    // admitted entries are the durable prefix
    return sync_directory(dir.value);                      // removed in memory; not durable until synced
}
namespace {
std::string format_token(std::uint64_t token) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = hex[token & 0xFU];
        token >>= 4;
    }
    return out;
}
bool parse_token(std::string_view text, std::uint64_t& out) {
    if (text.size() != 16) return false;
    std::uint64_t value = 0;
    for (const char c : text) {
        std::uint64_t digit = 0;
        if (c >= '0' && c <= '9') digit = static_cast<std::uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<std::uint64_t>(10 + (c - 'a'));
        else return false;
        value = (value << 4) | digit;
    }
    if (value == 0) return false;
    out = value;
    return true;
}
} // namespace
ProvisionalAdoptions::ProvisionalAdoptions(std::string path, std::uint32_t owner, std::string file)
    : directory_(std::move(path)), file_(std::move(file)), owner_(owner) {
    const auto reject = [this](const char* why) { reason_ = why; };
    Fd dir{directory(directory_, owner_)};
    if (dir.value < 0) { reject("state directory is missing, not private to its owner, or reached through a symlink"); return; }
    Fd input{::openat(dir.value, file_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (input.value < 0) {
        if (errno == ENOENT) { valid_ = true; return; }
        reject("state file cannot be opened (symlink or unreadable)");
        return;
    }
    struct stat st{};
    if (::fstat(input.value, &st) || !S_ISREG(st.st_mode) || st.st_uid != owner_ ||
        (st.st_mode & 07777) != 0600 || st.st_nlink != 1) {
        reject("state file is not a single-link regular 0600 file owned by the helper user");
        return;
    }
    constexpr std::size_t kRecordBytesV1 = 53; // 17 + 1 + 17 + 1 + 16 + 1
    constexpr std::size_t kRecordBytesV2 = 57; // 17 + 1 + 17 + 1 + 16 + 1 + 1 + 1 + 1 + 1
    constexpr std::size_t kMaxBytes = 3 + kLimit * kRecordBytesV2;
    if (st.st_size < 3 || static_cast<std::size_t>(st.st_size) > kMaxBytes) {
        reject("state file has an invalid size");
        return;
    }
    std::string text(static_cast<std::size_t>(st.st_size), '\0');
    ssize_t n;
    do { n = ::read(input.value, text.data(), text.size()); } while (n < 0 && errno == EINTR);
    if (n != st.st_size) { reject("state file could not be read completely"); return; }
    const bool v2 = text.starts_with("v2\n");
    const bool v1 = text.starts_with("v1\n");
    if ((!v1 && !v2) || text.back() != '\n') {
        reject("state file has an unknown version or a truncated record");
        return;
    }
    const std::size_t record_bytes = v2 ? kRecordBytesV2 : kRecordBytesV1;
    std::vector<Entry> parsed;
    for (std::size_t offset = 3; offset < text.size(); offset += record_bytes) {
        if (offset + record_bytes > text.size() || text[offset + 17] != ' ' ||
            text[offset + 35] != ' ' || parsed.size() >= kLimit) {
            reject("state file has a malformed or excess record");
            return;
        }
        Phase phase = Phase::provisional;
        bool was_revoked = false;
        if (v2) {
            if (text[offset + 52] != ' ' || text[offset + 54] != ' ' || text[offset + 56] != '\n') {
                reject("state file has a malformed v2 adoption record");
                return;
            }
            const char p = text[offset + 53];
            const char r = text[offset + 55];
            if ((p != 'P' && p != 'C') || (r != '0' && r != '1')) {
                reject("state file has an invalid v2 adoption state");
                return;
            }
            phase = static_cast<Phase>(p);
            was_revoked = (r == '1');
        } else if (text[offset + 52] != '\n') {
            reject("state file has a malformed v1 adoption record");
            return;
        }
        PeerIdentity peer{text.substr(offset, 17), text.substr(offset + 18, 17)};
        std::uint64_t token = 0;
        if (!address_valid(peer.address) || !address_valid(peer.adapter) ||
            !parse_token(std::string_view{text}.substr(offset + 36, 16), token) ||
            std::any_of(parsed.begin(), parsed.end(), [&](const Entry& e) { return e.peer == peer; })) {
            reject("state file has an invalid or duplicate adoption record");
            return;
        }
        parsed.push_back(Entry{std::move(peer), token, phase, was_revoked});
    }
    entries_ = std::move(parsed);
    valid_ = true;
    (void)sync_directory(dir.value);
}
bool ProvisionalAdoptions::contains(const PeerIdentity& peer) const {
    return valid_ && std::any_of(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.peer == peer; });
}
bool ProvisionalAdoptions::matches(const PeerIdentity& peer, std::uint64_t token, Phase phase) const {
    return valid_ && token != 0 &&
           std::any_of(entries_.begin(), entries_.end(),
                       [&](const Entry& e) { return e.peer == peer && e.token == token && e.phase == phase; });
}
bool ProvisionalAdoptions::sync_directory(int dir_fd) {
    if (fsync_retry(dir_fd)) {
        durable_ = false;
        return false;
    }
    durable_ = true;
    return true;
}
bool ProvisionalAdoptions::replace(int directory_fd, const std::vector<Entry>& next) {
    std::string data{"v2\n"};
    for (const auto& entry : next) {
        data += entry.peer.address + " " + entry.peer.adapter + " " + format_token(entry.token) + " ";
        data.push_back(static_cast<char>(entry.phase));
        data.push_back(' ');
        data.push_back(entry.was_revoked ? '1' : '0');
        data.push_back('\n');
    }
    const auto temp = staging_name(file_);
    Fd out{::openat(directory_fd, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)};
    if (out.value < 0) return false;
    const auto abandon = [&] { (void)::unlinkat(directory_fd, temp.c_str(), 0); return false; };
    if (::fchmod(out.value, 0600) || !write_all(out.value, data) || fsync_retry(out.value)) return abandon();
    const int closing = out.value; out.value = -1;
    if (::close(closing)) return abandon();
    int renamed;
    do { renamed = ::renameat(directory_fd, temp.c_str(), directory_fd, file_.c_str()); } while (renamed && errno == EINTR);
    if (renamed) return abandon();
    return true;
}
bool ProvisionalAdoptions::remember(const PeerIdentity& peer, std::uint64_t token, bool was_revoked) {
    if (!valid_ || !token || !address_valid(peer.address) || !address_valid(peer.adapter)) return false;
    Fd dir{directory(directory_, owner_)};
    if (dir.value < 0) return false;
    if (!durable_ && !sync_directory(dir.value)) return false;
    auto next = entries_;
    std::erase_if(next, [&](const Entry& e) { return e.peer == peer; });
    if (next.size() >= kLimit) return false;
    next.push_back(Entry{peer, token, Phase::provisional, was_revoked});
    if (!replace(dir.value, next)) return false;
    entries_ = std::move(next);
    return sync_directory(dir.value);
}
bool ProvisionalAdoptions::mark_committed(const PeerIdentity& peer, std::uint64_t token) {
    if (!valid_ || !token) return false;
    Fd dir{directory(directory_, owner_)};
    if (dir.value < 0) return false;
    if (!durable_ && !sync_directory(dir.value)) return false;
    auto next = entries_;
    const auto it = std::find_if(next.begin(), next.end(), [&](const Entry& e) {
        return e.peer == peer && e.token == token && e.phase == Phase::provisional;
    });
    if (it == next.end()) return false;
    it->phase = Phase::committed;
    if (!replace(dir.value, next)) return false;
    entries_ = std::move(next);
    return sync_directory(dir.value);
}
bool ProvisionalAdoptions::forget(const PeerIdentity& peer) {
    if (!valid_) return false;
    Fd dir{directory(directory_, owner_)};
    const auto at = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return e.peer == peer; });
    if (at == entries_.end()) {
        if (durable_) return true;
        return dir.value >= 0 && sync_directory(dir.value);
    }
    if (dir.value < 0) return false;
    auto next = entries_;
    next.erase(next.begin() + (at - entries_.begin()));
    if (!replace(dir.value, next)) return false;
    entries_ = std::move(next);
    return sync_directory(dir.value);
}
}
