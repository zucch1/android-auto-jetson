// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "pipeline_options.hpp"

#include <aa/core/Result.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aa::display {

class VideoPathReportQueue final {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kRetryInterval = std::chrono::milliseconds{500};

    // Returns true on a new result, including a refusal with an empty path.
    [[nodiscard]] bool update(std::uint64_t projection, std::string_view path, std::string_view cause) {
        if (projection == 0 || sealed_) return false;
        if (latest_ && latest_->projection != projection) clear();
        if (latest_ && latest_->path == path && latest_->cause == cause) return false;
        latest_ = Report{projection, std::string{path}, std::string{cause}};
        if (!next_attempt_) next_attempt_ = Clock::time_point::min();
        return true;
    }

    // Drive this from the display pump, even when no frames are decoded.
    [[nodiscard]] core::Result<void> flush(std::uint64_t projection, const auto& now, const auto& send) {
        if (!latest_) return {};
        if (latest_->projection != projection) {
            clear();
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
            clear();
        }
        return sent;
    }

    void reset() noexcept {
        if (!sealed_) clear();
    }
    // Review of #366 round 7: the restart exit's terminal report is the last
    // one. Later updates and resets are ignored; flush still delivers it.
    void seal() noexcept { sealed_ = true; }

    // A result is queued and not yet delivered.
    [[nodiscard]] bool pending() const noexcept { return latest_.has_value() && next_attempt_.has_value(); }
    // The next flush sends at once, whatever backoff an earlier failure set.
    void expedite() noexcept {
        if (pending()) next_attempt_ = Clock::time_point::min();
    }

private:
    void clear() noexcept {
        latest_.reset();
        next_attempt_.reset();
    }

    struct Report {
        std::uint64_t projection;
        std::string path;
        std::string cause;
    };
    std::optional<Report> latest_;
    std::optional<Clock::time_point> next_attempt_;
    bool sealed_{};
};

// Automatic video's one move from a failed zero-copy open to software (#186,
// #487). The receiver plans software only once it has accepted the refusal, so
// a rejected report must not reopen: that would try zero copy again.
class SoftwareFallback final {
public:
    void owe() noexcept { owed_ = true; }
    void reset() noexcept { owed_ = false; }
    // After each report flush. True once, when the decoder may reopen.
    [[nodiscard]] bool take(bool sent, bool pending, bool projecting) noexcept {
        if (!owed_ || pending || !projecting) return false;
        owed_ = false;
        return sent;
    }

private:
    bool owed_{};
};

// Review of #366 rounds 5-6: the last report before a restart exit. The exit
// itself never depends on the report: begin() arms a standalone timer that
// exits at kDeadline, losing the receiver exits at once, and the pump only
// attempts delivery through step(). Each attempt ignores the queue's backoff
// and attempts repeat every kRetry; delivery or rejection, or a lost
// projection, exits early. Never waits.
class TerminalReportExit final {
public:
    using Clock = VideoPathReportQueue::Clock;
    static constexpr auto kDeadline = std::chrono::milliseconds{500};
    static constexpr auto kRetry = std::chrono::milliseconds{50};

    // `exit` ends the process run; `schedule(delay, fn)` runs fn once later
    // on this thread (a single-shot timer).
    explicit TerminalReportExit(std::function<void()> exit) : exit_(std::move(exit)) {}

    void begin(Clock::time_point now, const auto& schedule) {
        if (active()) return;
        deadline_ = now + kDeadline;
        next_ = now;
        schedule(kDeadline, [this] { finish(); });
    }
    [[nodiscard]] bool active() const noexcept { return deadline_.has_value(); }
    [[nodiscard]] bool finished() const noexcept { return finished_; }

    // The receiver is gone: nothing more can be delivered.
    void receiver_lost() {
        if (active()) finish();
    }

    // One delivery attempt from the pump; exits once there is nothing left
    // to try.
    void step(VideoPathReportQueue& queue, std::uint64_t projection, Clock::time_point now, const auto& send) {
        if (!active() || finished_) return;
        if (projection == 0 || !queue.pending() || now >= *deadline_) {
            finish();
            return;
        }
        if (now < next_) return;
        next_ = now + kRetry;
        queue.expedite();
        static_cast<void>(queue.flush(projection, [now] { return now; }, send));
        if (!queue.pending()) finish();
    }

private:
    void finish() {
        if (finished_) return;
        finished_ = true;
        exit_();
    }

    std::function<void()> exit_;
    std::optional<Clock::time_point> deadline_;
    Clock::time_point next_{};
    bool finished_{};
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
    // Cause and remedy first: on a small pane the tail is what gets elided.
    std::string notice = "Video profile " + profile + " is unavailable. Press F12 to choose another.";
    if (!recommended.empty()) notice += " Recommended: " + recommended + ".";
    notice += " No phone session starts until then.";
    return notice;
}

// The error-bar line for a GetContentMarginsStatus `reason` (#346): when the
// receiver ran a session on its baseline (offer_unchecked, offer_refused),
// "Restart projection to apply." no longer holds. observe() returns the text to
// show when the reason appears or changes, an empty string to clear the line
// it showed once the key disappears (only if that line is still shown), and
// nothing otherwise, so later feedback is not overwritten every poll.
class MarginsReasonLine final {
public:
    [[nodiscard]] std::optional<std::string> observe(const std::map<std::string, std::string>& status,
                                                     std::string_view shown_error) {
        const auto reason = status.find("reason");
        if (reason != status.end()) {
            auto message = "Margins not applied (" + reason->second + ")";
            if (message == message_) return std::nullopt;
            message_ = message;
            return message;
        }
        if (message_.empty()) return std::nullopt;
        const bool still_shown = shown_error == message_;
        message_.clear();
        return still_shown ? std::optional<std::string>{std::string{}} : std::nullopt;
    }
    void reset() noexcept { message_.clear(); }

private:
    std::string message_;
};

// Keeps the profile notice up to date while projection waits on it (#347),
// driven by a display timer without blocking the GUI thread. Settings are read
// every kRefresh through a nonblocking poll. The option list is read only when
// the refused profile first appears or changes. The notice has its own display
// line, so save feedback never replaces it.
class ProfileNoticeMonitor final {
public:
    using Clock = std::chrono::steady_clock;
    using Settings = std::map<std::string, std::string>;
    using Options = std::vector<std::map<std::string, std::string>>;
    static constexpr auto kRefresh = std::chrono::seconds{2};

    // waiting: projecting with no decoder and video settings supported.
    // poll_settings/poll_options: Result<optional<...>>, empty while pending.
    // show(text): sets the display's notice line (empty clears it).
    void tick(bool waiting, Clock::time_point now, const auto& poll_settings, const auto& poll_options,
              const auto& show) {
        if (!waiting) interrupt(show);
        if (options_pending_) {
            const auto options = poll_options();
            if (!options) {
                options_pending_ = false;
                options_stale_ = false;
            } else if (options.value()) {
                options_pending_ = false;
                // A list asked for before the wait was interrupted is dropped.
                if (!std::exchange(options_stale_, false)) {
                    options_ = std::move(*options.value());
                    options_key_ = pending_key_;
                    // Name the recommendation the list gives once it arrives.
                    if (waiting && !notice_.empty() && options_key_ == settings_key_) {
                        set_notice(profile_unavailable_notice(settings_, options_), show);
                    }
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
                settings_stale_ = false;
            } else if (settings.value()) {
                settings_pending_ = false;
                // A reply to a query sent before the wait was interrupted,
                // even if a new wait has begun since, is discarded (#353).
                if (!std::exchange(settings_stale_, false) && waiting) {
                    observe(*settings.value(), poll_options, show);
                }
            }
        }
    }

    // The wait ended or its cause changed: a confirmed projection stop, a
    // decoder start, or a successful profile save (#353). The notice clears
    // and replies to queries already sent are discarded when they arrive, so
    // a new wait only shows what the receiver reports after this call.
    void interrupt(const auto& show) {
        settings_stale_ = settings_stale_ || settings_pending_;
        options_stale_ = options_stale_ || options_pending_;
        next_settings_ = {};
        set_notice({}, show);
    }

    // The receiver connection is gone, and its outstanding queries with it:
    // forget them (a new connection's first reply is not stale) and clear.
    void reset(const auto& show) {
        auto notice = std::move(notice_);
        *this = ProfileNoticeMonitor{};
        if (!notice.empty()) show(notice_);
    }

    [[nodiscard]] const std::string& notice() const noexcept { return notice_; }

private:
    void observe(const Settings& settings, const auto& poll_options, const auto& show) {
        const auto status = settings.find("profile.status");
        if (status == settings.end() || status->second != "profile_unavailable") {
            set_notice({}, show);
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
        set_notice(profile_unavailable_notice(settings, key == options_key_ ? options_ : Options{}), show);
    }

    void set_notice(std::string notice, const auto& show) {
        if (notice == notice_) return;
        if (notice.empty()) options_key_.clear();
        notice_ = std::move(notice);
        show(notice_);
    }

    std::string notice_;
    bool settings_pending_{};
    bool options_pending_{};
    bool settings_stale_{};
    bool options_stale_{};
    Clock::time_point next_settings_{};
    Settings settings_;
    std::string settings_key_;
    Options options_;
    std::string options_key_;
    std::string pending_key_;
};

} // namespace aa::display
