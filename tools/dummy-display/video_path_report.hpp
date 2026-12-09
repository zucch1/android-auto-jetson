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
    explicit TelemetryPath(VideoPath initial) noexcept : initial_(initial), path_(initial) {}
    void opened(VideoPath path) noexcept { path_.store(path); }
    void refused() noexcept { path_.store(VideoPath::automatic); }
    // The decoder closed with its projection: the next one starts unlabelled.
    void reset() noexcept { path_.store(initial_); }
    [[nodiscard]] VideoPath current() const noexcept { return path_.load(); }
    void annotate(std::string& line) const { annotate_video_path(line, current()); }

private:
    VideoPath initial_;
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

// Keeps the profile notice on screen while projection waits on it (#347),
// driven by a display timer without blocking the GUI thread. Settings are read
// every kRefresh through a nonblocking poll. The option list is read only when
// the refused profile first appears or changes. Each settings result shows the
// notice again if other feedback replaced it, so the blocker stays visible.
class ProfileNoticeMonitor final {
public:
    using Clock = std::chrono::steady_clock;
    using Settings = std::map<std::string, std::string>;
    using Options = std::vector<std::map<std::string, std::string>>;
    static constexpr auto kRefresh = std::chrono::seconds{2};

    // waiting: projecting with no decoder and video settings supported.
    // poll_settings/poll_options: Result<optional<...>>, empty while pending.
    // shown()/show(text): the display's status line.
    void tick(bool waiting, Clock::time_point now, const auto& poll_settings, const auto& poll_options,
              const auto& shown, const auto& show) {
        if (options_pending_) {
            const auto options = poll_options();
            if (!options) {
                options_pending_ = false;
            } else if (options.value()) {
                options_pending_ = false;
                options_ = std::move(*options.value());
                options_key_ = pending_key_;
                // Name the recommendation the list gives once it arrives.
                if (waiting && !notice_.empty() && options_key_ == settings_key_) {
                    set_notice(profile_unavailable_notice(settings_, options_), shown, show);
                    assert_notice(shown, show);
                }
            }
        }
        if (!settings_pending_ && waiting && now >= next_settings_) {
            settings_pending_ = true;
            next_settings_ = now + kRefresh;
        }
        if (settings_pending_) {
            const auto settings = poll_settings();
            if (!settings) {
                settings_pending_ = false;
            } else if (settings.value()) {
                settings_pending_ = false;
                // A reply for a wait that has since ended is discarded.
                if (waiting) observe(*settings.value(), poll_options, shown, show);
            }
        }
        if (!waiting) {
            set_notice({}, shown, show);
            next_settings_ = {};
        }
    }

    // Save feedback from the F12 dialog, with the notice kept beside it.
    [[nodiscard]] std::string with_feedback(std::string_view feedback) const {
        std::string text{feedback};
        if (!notice_.empty()) text.append(" ").append(notice_);
        return text;
    }

    [[nodiscard]] const std::string& notice() const noexcept { return notice_; }

private:
    void observe(const Settings& settings, const auto& poll_options, const auto& shown, const auto& show) {
        const auto status = settings.find("profile.status");
        if (status == settings.end() || status->second != "profile_unavailable") {
            set_notice({}, shown, show);
            return;
        }
        const auto session = settings.find("session.profile");
        const auto key = session == settings.end() ? std::string{} : session->second;
        settings_ = settings;
        settings_key_ = key;
        if (key != options_key_ && !options_pending_) {
            pending_key_ = key;
            options_pending_ = true;
            const auto options = poll_options();
            if (!options) {
                options_pending_ = false;
            } else if (options.value()) {
                options_pending_ = false;
                options_ = std::move(*options.value());
                options_key_ = key;
            }
        }
        const auto& options = key == options_key_ ? options_ : Options{};
        set_notice(profile_unavailable_notice(settings, options), shown, show);
        assert_notice(shown, show);
    }

    void set_notice(std::string notice, const auto& shown, const auto& show) {
        if (notice == notice_) return;
        if (notice.empty()) {
            if (!notice_.empty() && std::string{shown()}.find(notice_) != std::string::npos) show(std::string{});
            notice_.clear();
            options_key_.clear();
            return;
        }
        notice_ = std::move(notice);
    }

    void assert_notice(const auto& shown, const auto& show) {
        if (!notice_.empty() && std::string{shown()}.find(notice_) == std::string::npos) show(notice_);
    }

    std::string notice_;
    bool settings_pending_{};
    bool options_pending_{};
    Clock::time_point next_settings_{};
    Settings settings_;
    std::string settings_key_;
    Options options_;
    std::string options_key_;
    std::string pending_key_;
};

} // namespace aa::display
