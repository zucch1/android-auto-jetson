// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/PlatformProbe.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace aa::consumer::gpu {

namespace {

std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return text;
}

bool all_digits(std::string_view text) {
    return !text.empty()
        && std::all_of(text.begin(), text.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
}

std::optional<std::string> read_file(const std::string& path) {
    std::ifstream stream{path, std::ios::binary};
    if (!stream) {
        return std::nullopt;
    }
    std::ostringstream content;
    content << stream.rdbuf();
    if (stream.bad()) {
        return std::nullopt;
    }
    return content.str();
}

struct FileIdentity final {
    unsigned long major{};
    unsigned long minor{};
    unsigned long long inode{};
    bool operator==(const FileIdentity&) const = default;
};

// Device and inode of the file-backed mapping holding `address`, from
// /proc/self/maps. None when no mapping holds it, the mapping is anonymous,
// or its file was unlinked or replaced (" (deleted)").
std::optional<FileIdentity> mapping_identity(const void* address) {
    std::ifstream maps{"/proc/self/maps"};
    const auto target = reinterpret_cast<std::uintptr_t>(address);
    std::string line;
    while (std::getline(maps, line)) {
        unsigned long long start = 0;
        unsigned long long end = 0;
        unsigned long long offset = 0;
        FileIdentity identity;
        char perms[5] = {};
        int path_at = 0;
        if (std::sscanf(line.c_str(), "%llx-%llx %4s %llx %lx:%lx %llu %n", &start, &end, perms, &offset,
                        &identity.major, &identity.minor, &identity.inode, &path_at)
            < 7) {
            continue;
        }
        if (target < start || target >= end) {
            continue;
        }
        const std::string_view path = path_at > 0 ? std::string_view{line}.substr(static_cast<std::size_t>(path_at))
                                                  : std::string_view{};
        if (identity.inode == 0 || path.empty() || path.ends_with(" (deleted)")) {
            return std::nullopt;
        }
        return identity;
    }
    return std::nullopt;
}

// Digest of the file at `path`, only when it is the file mapped at `address`:
// the descriptor that is hashed is the one whose device and inode are
// compared, so no replacement between check and read goes unnoticed.
std::optional<std::string> loaded_library_digest(const std::string& path, const void* address) {
    if (path.empty() || address == nullptr) {
        return std::nullopt;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::nullopt;
    }
    std::optional<std::string> digest;
    struct stat status {};
    if (::fstat(fd, &status) == 0 && S_ISREG(status.st_mode)) {
        const FileIdentity opened{major(status.st_dev), minor(status.st_dev),
                                  static_cast<unsigned long long>(status.st_ino)};
        if (const auto mapped = mapping_identity(address); mapped && *mapped == opened) {
            std::string content;
            char buffer[65536];
            ssize_t got = 0;
            while ((got = ::read(fd, buffer, sizeof buffer)) > 0) {
                content.append(buffer, static_cast<std::size_t>(got));
            }
            if (got == 0 && !content.empty()) {
                digest = content_digest(content);
            }
        }
    }
    ::close(fd);
    return digest;
}

} // namespace

std::optional<std::string> parse_l4t_release(std::string_view text) {
    // First line only: "# R39 (release), REVISION: 2.2, GCID: 48648412, ..."
    const auto newline = text.find('\n');
    std::string_view line = trim(text.substr(0, newline));
    if (!line.starts_with("# R")) {
        return std::nullopt;
    }
    line.remove_prefix(3);
    const auto space = line.find(' ');
    if (space == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view major = line.substr(0, space);
    if (!all_digits(major)) {
        return std::nullopt;
    }
    constexpr std::string_view revision_tag = "REVISION: ";
    const auto revision_at = line.find(revision_tag);
    if (revision_at == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view revision = line.substr(revision_at + revision_tag.size());
    revision = revision.substr(0, revision.find(','));
    revision = trim(revision);
    const auto dot = revision.find('.');
    if (dot == std::string_view::npos || !all_digits(revision.substr(0, dot)) || !all_digits(revision.substr(dot + 1))) {
        return std::nullopt;
    }
    return "R" + std::string{major} + "." + std::string{revision};
}

std::vector<std::pair<std::string, std::string>> parse_dpkg_versions(std::string_view status,
                                                                     const std::vector<std::string>& names) {
    std::vector<std::pair<std::string, std::string>> versions;
    std::string package;
    std::string version;
    bool installed = false;
    const auto flush = [&] {
        if (installed && !version.empty()
            && std::find(names.begin(), names.end(), package) != names.end()) {
            versions.emplace_back(package, version);
        }
        package.clear();
        version.clear();
        installed = false;
    };
    std::size_t start = 0;
    while (start <= status.size()) {
        const auto end = status.find('\n', start);
        const std::string_view line = status.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (trim(line).empty()) {
            flush();
        } else if (line.starts_with("Package:")) {
            package = std::string{trim(line.substr(8))};
        } else if (line.starts_with("Version:")) {
            version = std::string{trim(line.substr(8))};
        } else if (line.starts_with("Status:")) {
            installed = trim(line.substr(7)) == "install ok installed";
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    flush();
    std::sort(versions.begin(), versions.end());
    return versions;
}

std::string parse_device_tree_module(std::string_view compatible) {
    return std::string{trim(compatible.substr(0, compatible.find('\0')))};
}

std::string content_digest(std::string_view content) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const char byte : content) {
        hash ^= static_cast<unsigned char>(byte);
        hash *= 0x100000001b3ULL;
    }
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(hash));
    return std::string{"fnv1a64:"} + hex + ':' + std::to_string(content.size());
}

const std::vector<std::string>& fingerprint_packages() {
    static const std::vector<std::string> packages{
        "nvidia-l4t-core",
        "nvidia-l4t-kernel",
        "nvidia-l4t-multimedia",
        "nvidia-l4t-multimedia-openrm",
        "nvidia-l4t-3d-core",
        "nvidia-l4t-gstreamer",
        "libv4l-0",
        "libegl1",
    };
    return packages;
}

FingerprintResult collect_platform_fingerprint(const FingerprintSources& sources) {
    FingerprintResult result;
    const auto release_text = read_file(sources.nv_tegra_release_path);
    if (!release_text) {
        result.refusal = Refusal{GpuRefusal::runtime_missing, "l4t_release_unreadable"};
        return result;
    }
    const auto release = parse_l4t_release(*release_text);
    if (!release) {
        result.refusal = Refusal{GpuRefusal::runtime_missing, "l4t_release_unparsed"};
        return result;
    }
    const auto status = read_file(sources.dpkg_status_path);
    if (!status) {
        result.refusal = Refusal{GpuRefusal::runtime_missing, "package_database_unreadable"};
        return result;
    }
    PlatformFingerprint fingerprint;
    fingerprint.l4t_release = *release;
    fingerprint.packages = parse_dpkg_versions(*status, fingerprint_packages());
    if (fingerprint.package_version(kMultimediaPackage).empty()) {
        result.refusal = Refusal{GpuRefusal::runtime_missing, "multimedia_package_missing"};
        return result;
    }
    if (sources.kernel_release_override) {
        fingerprint.kernel_release = *sources.kernel_release_override;
    } else {
        utsname name{};
        if (uname(&name) != 0) {
            result.refusal = Refusal{GpuRefusal::runtime_missing, "kernel_release_unreadable"};
            return result;
        }
        fingerprint.kernel_release = name.release;
    }
    if (sources.egl_vendor.empty() || sources.egl_version.empty()) {
        result.refusal = Refusal{GpuRefusal::runtime_missing, "egl_identity_missing"};
        return result;
    }
    fingerprint.egl_vendor = sources.egl_vendor;
    fingerprint.egl_version = sources.egl_version;
    // Missing module or library identity is recorded empty, never guessed;
    // the allowlist refuses it (§3 rule 3).
    if (const auto compatible = read_file(sources.device_tree_compatible_path)) {
        fingerprint.module = parse_device_tree_module(*compatible);
    }
    if (auto digest = loaded_library_digest(sources.decoder_library, sources.decoder_library_address)) {
        fingerprint.decoder_library = sources.decoder_library;
        fingerprint.decoder_library_digest = std::move(*digest);
    }
    result.fingerprint = std::move(fingerprint);
    return result;
}

} // namespace aa::consumer::gpu
