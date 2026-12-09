// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "pipeline_options.hpp"

#include <aa/core/Result.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aa::display {

class VideoPathReportQueue final {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kRetryInterval = std::chrono::milliseconds{500};

    // Returns true on a new result, including a refusal with an empty path.
    [[nodiscard]] bool update(std::uint64_t projection, std::string_view path, std::string_view cause) {
        if (projection == 0) return false;
        if (latest_ && latest_->projection != projection) reset();
        if (latest_ && latest_->path == path && latest_->cause == cause) return false;
        latest_ = Report{projection, std::string{path}, std::string{cause}};
        if (!next_attempt_) next_attempt_ = Clock::time_point::min();
        return true;
    }

    // Drive this from the display pump, even when no frames are decoded.
    [[nodiscard]] core::Result<void> flush(std::uint64_t projection, const auto& now, const auto& send) {
        if (!latest_) return {};
        if (latest_->projection != projection) {
            reset();
            return {};
        }
        if (!next_attempt_ || now() < *next_attempt_) return {};

        const auto sent = send(latest_->projection, latest_->path, latest_->cause);
        if (sent) {
            next_attempt_.reset();
        } else if (sent.error().code() == ErrorCode::timeout ||
                   sent.error().code() == ErrorCode::transport_io ||
                   sent.error().code() == ErrorCode::transport_unavailable) {
            next_attempt_ = now() + kRetryInterval;
        } else {
            // The receiver rejects a report whose projection already ended.
            reset();
        }
        return sent;
    }

    void reset() noexcept {
        latest_.reset();
        next_attempt_.reset();
    }

private:
    struct Report {
        std::uint64_t projection;
        std::string path;
        std::string cause;
    };
    std::optional<Report> latest_;
    std::optional<Clock::time_point> next_attempt_;
};

// Adds the effective path to a video_* telemetry record (gpu-video.md §10).
// VideoPath::automatic means no path runs and is written as null.
inline void annotate_video_path(std::string& line, VideoPath path) {
    // Control replies, errors and the terminal completion record have existing schemas.
    if (!line.starts_with("{\"event\":\"video_")) { return; }
    const auto end = line.find_last_not_of("\r\n");
    if (end != std::string::npos && line.front() == '{' && line[end] == '}' &&
        line.find("\"video_path\":") == std::string::npos) {
        line.insert(end, path == VideoPath::automatic ? ",\"video_path\":null"
            : ",\"video_path\":\"" + std::string(video_path_name(path)) + "\"");
    }
}

// The path telemetry records name. It is the path a decoder runs, kept apart
// from the requested route so a refused open reads as no path (#348) while the
// exit rules still see the route that was asked for. An API-planned display has
// no path before its first open.
class TelemetryPath final {
public:
    explicit TelemetryPath(VideoPath initial) noexcept : path_(initial) {}
    void opened(VideoPath path) noexcept { path_.store(path); }
    void refused() noexcept { path_.store(VideoPath::automatic); }
    [[nodiscard]] VideoPath current() const noexcept { return path_.load(); }
    void annotate(std::string& line) const { annotate_video_path(line, current()); }

private:
    std::atomic<VideoPath> path_;
};

// The notice a display shows while projection waits on a saved profile the
// receiver no longer offers (#347). Empty when the settings show no such cause.
inline std::string profile_unavailable_notice(const std::map<std::string, std::string>& settings,
                                              const std::vector<std::map<std::string, std::string>>& options) {
    const auto field = [&](const char* key) {
        const auto found = settings.find(key);
        return found == settings.end() ? std::string{} : found->second;
    };
    if (field("profile.status") != "profile_unavailable") return {};
    auto profile = field("session.profile");
    if (profile.empty()) profile = field("requested.profile");
    std::string recommended;
    for (const auto& option : options) {
        const auto value = option.find("value");
        const auto kind = option.find("kind");
        const auto flag = option.find("recommended");
        if (value != option.end() && kind != option.end() && kind->second == "profile" &&
            flag != option.end() && flag->second == "true") {
            recommended = value->second;
            break;
        }
    }
    if (recommended.empty()) recommended = field("preferred.profile");
    std::string notice = "Video profile unavailable (" + profile + "). No phone session starts.";
    if (!recommended.empty()) notice += " Recommended profile: " + recommended + ".";
    notice += " Press F12 to choose another profile.";
    return notice;
}

} // namespace aa::display
