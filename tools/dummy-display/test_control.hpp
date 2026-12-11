// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// TEST-ONLY stdin control channel for the shipped aa-dummy-display (task 24).
// Enabled solely via the explicit --test-only-control-stdin flag; without it
// the channel never touches stdin and the app behaves exactly as before. It
// exists so executable-level tests can drive the SHIPPED binary's real event
// loop and real widget handlers (the same code paths a human keyboard/mouse
// would reach) and read observable status back - never a production control
// surface (no production UI/settings/app-host scope, task 44 owns that).

#include "../json_stdout.hpp"
#include <aa/display/Display.hpp>
#include <aa/display/TelemetryWriter.hpp>

#include "ProjectionWidget.hpp"

#include <QShortcut>
#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QTimer>
#include <QWidget>

#include <array>
#include <charconv>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace aa::display::testcontrol {

struct Status final {
    DisplayState state{DisplayState::unavailable};
    std::uint64_t frames_presented{};
    std::uint64_t frames_painted{};
    std::uint64_t frames_lost_retention{};
    std::uint64_t frames_lost_capacity{};
    std::uint64_t frames_lost_eos{};
    std::uint64_t frames_lost_close{};
    std::uint64_t frames_discarded_awaiting_idr{};
    bool awaiting_idr{};
    bool helper_started{};
    std::uint64_t input_sent{};
    std::uint64_t input_dropped{};
    std::string input_last_error{};
    std::string last_error{};
    bool render_ok{};
    int render_width{};
    int render_height{};
};

class Channel final {
public:
    using StatusProbe = std::function<Status()>;

    // Replies go through `writer` when given, so a stalled stdout never
    // blocks the GUI event loop that dispatches these commands.
    Channel(qt_adapter::ProjectionWidget& widget, StatusProbe probe,
            TelemetryWriter* writer = nullptr)
        : widget_(widget), probe_(std::move(probe)), writer_(writer) {
        const int flags = ::fcntl(0, F_GETFL, 0);
        if (flags >= 0) {
            static_cast<void>(::fcntl(0, F_SETFL, flags | O_NONBLOCK));
        }
        QObject::connect(&poll_, &QTimer::timeout, [this] { drain(); });
        poll_.start(50);
        write_line("{\"event\":\"ready\"}");
    }

    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    // The margin hook's answer to a SetContentMargins result. A refusal comes
    // back from ControlBusClient as invalid_argument.
    static qt_adapter::ProjectionWidget::MarginReply margin_reply_for(const aa::core::Result<std::string>& outcome) {
        using Reply = qt_adapter::ProjectionWidget::MarginReply;
        if (outcome) return Reply{Reply::Status::accepted, outcome.value()};
        const bool refused = outcome.error().code() == aa::ErrorCode::invalid_argument;
        return Reply{refused ? Reply::Status::refused : Reply::Status::failed, {}};
    }

    // Reply to the `margins` command: err without a sent request, err with a
    // reason when the receiver refused it, dropped while an earlier request
    // is still pending, otherwise ok with the receiver's outcome token.
    static std::string margins_reply_line(
        const std::optional<qt_adapter::ProjectionWidget::MarginReply>& reply) {
        using Status = qt_adapter::ProjectionWidget::MarginReply::Status;
        if (!reply) return "{\"event\":\"err\",\"cmd\":\"margins\"}";
        switch (reply->status) {
        case Status::refused: return "{\"event\":\"err\",\"cmd\":\"margins\",\"reason\":\"invalid_args\"}";
        case Status::failed: return "{\"event\":\"err\",\"cmd\":\"margins\",\"reason\":\"failed\"}";
        case Status::dropped: return "{\"event\":\"dropped\",\"cmd\":\"margins\",\"reason\":\"pending\"}";
        case Status::accepted: break;
        }
        // Receiver outcome tokens are fixed lowercase words; no escaping needed.
        return "{\"event\":\"ok\",\"cmd\":\"margins\",\"outcome\":\"" + reply->outcome + "\"}";
    }

    // Test-only `description key=value ...` command (#221 phase 4): sends
    // SetDisplayDescription with exactly these fields (none clears the
    // request). nullopt from the hook: no receiver advertises the method.
    using DescriptionHook =
        std::function<std::optional<aa::core::Result<void>>(const std::map<std::string, std::string>&)>;
    void set_description_hook(DescriptionHook hook) { description_ = std::move(hook); }

    // Reply to the `daynight` command: err without a receiver that
    // advertises display.day_night or when the call failed.
    static std::string day_night_reply_line(const std::optional<bool>& sent) {
        if (!sent) return "{\"event\":\"err\",\"cmd\":\"daynight\"}";
        return *sent ? "{\"event\":\"ok\",\"cmd\":\"daynight\"}"
                     : "{\"event\":\"err\",\"cmd\":\"daynight\",\"reason\":\"failed\"}";
    }
    // Test-only settings commands (#221 apply now): `apply`, `apply_status`
    // and `video path|profile VALUE`. The hook returns the reply line, or
    // nullopt for a command it does not handle.
    using SettingsHook = std::function<std::optional<std::string>(const std::vector<std::string>&)>;
    void set_settings_hook(SettingsHook hook) { settings_ = std::move(hook); }

    static std::string description_reply_line(const std::optional<aa::core::Result<void>>& result) {
        if (!result) return "{\"event\":\"err\",\"cmd\":\"description\"}";
        if (result.value()) return "{\"event\":\"ok\",\"cmd\":\"description\"}";
        switch (result.value().error().code()) {
        case aa::ErrorCode::invalid_argument:
            return "{\"event\":\"err\",\"cmd\":\"description\",\"reason\":\"invalid_args\"}";
        case aa::ErrorCode::trust_store_not_durable:
            return "{\"event\":\"ok\",\"cmd\":\"description\",\"reason\":\"not_durable\"}";
        default: return "{\"event\":\"err\",\"cmd\":\"description\",\"reason\":\"failed\"}";
        }
    }

    // `key=value` tokens after the command word; nullopt on a malformed or
    // repeated key.
    static std::optional<std::map<std::string, std::string>> description_fields(
        const std::vector<std::string>& tok) {
        std::map<std::string, std::string> fields;
        for (std::size_t i = 1; i < tok.size(); ++i) {
            const auto equals = tok[i].find('=');
            if (equals == std::string::npos || equals == 0 ||
                !fields.emplace(tok[i].substr(0, equals), tok[i].substr(equals + 1)).second) {
                return std::nullopt;
            }
        }
        return fields;
    }

private:
    static constexpr std::size_t kMaxLine = 512;

    static int key_from_name(std::string_view name) {
        if (name.size() == 1) {
            const char c = name[0];
            if (c >= 'a' && c <= 'z') {
                return Qt::Key_A + (c - 'a');
            }
            if (c >= 'A' && c <= 'Z') {
                return Qt::Key_A + (c - 'A');
            }
            if (c >= '0' && c <= '9') {
                return Qt::Key_0 + (c - '0');
            }
        }
        if (name == "f5") return Qt::Key_F5;
        if (name == "f6") return Qt::Key_F6;
        if (name == "up") return Qt::Key_Up;
        if (name == "down") return Qt::Key_Down;
        if (name == "left") return Qt::Key_Left;
        if (name == "right") return Qt::Key_Right;
        if (name == "enter") return Qt::Key_Return;
        if (name == "backspace") return Qt::Key_Backspace;
        if (name == "escape") return Qt::Key_Escape;
        if (name == "space") return Qt::Key_Space;
        return 0;
    }

    void write_line(const std::string& line) {
        if (writer_ != nullptr) {
            static_cast<void>(writer_->enqueue(line));
            return;
        }
        const std::string out = line + "\n";
        std::size_t off = 0;
        while (off < out.size()) {
            const ssize_t n = ::write(aa::tools::json_fd(), out.data() + off, out.size() - off);
            if (n <= 0) {
                return;
            }
            off += static_cast<std::size_t>(n);
        }
    }

    void post_key(int key, bool press) {
        QKeyEvent event(press ? QEvent::KeyPress : QEvent::KeyRelease, key, Qt::NoModifier);
        QApplication::sendEvent(&widget_, &event);
    }

    void post_touch(std::string_view action, int x, int y) {
        const QPointF at(static_cast<qreal>(x), static_cast<qreal>(y));
        QEvent::Type type = QEvent::MouseMove;
        Qt::MouseButton button = Qt::NoButton;
        if (action == "down") {
            type = QEvent::MouseButtonPress;
            button = Qt::LeftButton;
        } else if (action == "up") {
            type = QEvent::MouseButtonRelease;
            button = Qt::LeftButton;
        }
        QMouseEvent event(type, at, at, button, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&widget_, &event);
    }

    std::string status_json() const {
        const Status s = probe_ ? probe_() : Status{};
        const auto state = to_string(s.state);
        std::string out = "{\"event\":\"status\",\"state\":\"";
        out.append(state);
        out += "\",\"frames_presented\":" + std::to_string(s.frames_presented);
        out += ",\"frames_painted\":" + std::to_string(s.frames_painted);
        out += ",\"frames_lost_retention\":" + std::to_string(s.frames_lost_retention);
        out += ",\"frames_lost_capacity\":" + std::to_string(s.frames_lost_capacity);
        out += ",\"frames_lost_eos\":" + std::to_string(s.frames_lost_eos);
        out += ",\"frames_lost_close\":" + std::to_string(s.frames_lost_close);
        out += ",\"frames_discarded_awaiting_idr\":"
            + std::to_string(s.frames_discarded_awaiting_idr);
        out += ",\"awaiting_idr\":";
        out += s.awaiting_idr ? "true" : "false";
        out += ",\"helper_started\":";
        out += s.helper_started ? "true" : "false";
        out += ",\"input_sent\":" + std::to_string(s.input_sent);
        out += ",\"input_dropped\":" + std::to_string(s.input_dropped);
        out += ",\"input_last_error\":\"" + s.input_last_error + "\"";
        out += ",\"last_error\":\"" + s.last_error + "\"";
        out += ",\"render_ok\":";
        out += s.render_ok ? "true" : "false";
        out += ",\"render_width\":" + std::to_string(s.render_width);
        out += ",\"render_height\":" + std::to_string(s.render_height);
        out += "}";
        return out;
    }

    void dispatch(const std::string& line) {
        const std::vector<std::string> tok = split(line);
        if (tok.empty()) {
            return;
        }
        if (tok[0] == "status") {
            // `status <id>` echoes a caller's request id (1-32 of [A-Za-z0-9_-])
            // so a gate binds the reply to its own request, never to an
            // older status line still in the log (#90 review 4).
            auto line = status_json();
            if (tok.size() == 2 && request_id_ok(tok[1]) && line.size() > 1 && line.back() == '}') {
                line.pop_back();
                line += ",\"request\":\"" + tok[1] + "\"}";
            }
            write_line(line);
            return;
        }
        if (tok[0] == "key" && tok.size() == 3) {
            const int key = key_from_name(tok[1]);
            if (key == 0 || (tok[2] != "press" && tok[2] != "release")) {
                write_line("{\"event\":\"err\",\"cmd\":\"key\"}");
                return;
            }
            post_key(key, tok[2] == "press");
            write_line("{\"event\":\"ok\",\"cmd\":\"key\"}");
            return;
        }
        if (tok[0] == "touch" && tok.size() == 4) {
            const int x = std::atoi(tok[2].c_str());
            const int y = std::atoi(tok[3].c_str());
            post_touch(tok[1], x, y);
            write_line("{\"event\":\"ok\",\"cmd\":\"touch\"}");
            return;
        }
        if (tok[0] == "start" && tok.size() == 1) {
            post_key(Qt::Key_F5, true);
            post_key(Qt::Key_F5, false);
            write_line("{\"event\":\"ok\",\"cmd\":\"start\"}");
            return;
        }
        if (tok[0] == "stop" && tok.size() == 1) {
            post_key(Qt::Key_F6, true);
            post_key(Qt::Key_F6, false);
            write_line("{\"event\":\"ok\",\"cmd\":\"stop\"}");
            return;
        }
        if (tok[0] == "shortcut" && tok.size() == 2 &&
            (tok[1] == "f7" || tok[1] == "f8" || tok[1] == "f9")) {
            // Test-only: fire the display's F7 (mode), F8 (wired) or F9 (wireless) shortcut.
            const QKeySequence want{tok[1] == "f7" ? Qt::Key_F7 : tok[1] == "f8" ? Qt::Key_F8 : Qt::Key_F9};
            bool fired = false;
            for (QShortcut* shortcut : widget_.findChildren<QShortcut*>()) {
                if (shortcut->key() == want) {
                    QMetaObject::invokeMethod(shortcut, "activated");
                    fired = true;
                }
            }
            write_line(fired ? "{\"event\":\"ok\",\"cmd\":\"shortcut\"}"
                             : "{\"event\":\"err\",\"cmd\":\"shortcut\"}");
            return;
        }
        if (tok[0] == "margins" && tok.size() == 5) {
            // Test-only: request arbitrary top, bottom, left, right stream
            // margins through the same hook as Alt+1/2/3 (#335).
            std::array<std::uint32_t, 4> edge{};
            bool parsed = true;
            for (std::size_t i = 0; i < edge.size(); ++i) {
                const auto& text = tok[i + 1];
                const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), edge[i]);
                parsed = parsed && error == std::errc{} && end == text.data() + text.size();
            }
            write_line(margins_reply_line(parsed ? widget_.request_content_margins({edge[0], edge[1], edge[2], edge[3]})
                                                 : std::nullopt));
            return;
        }
        if (tok[0] == "description") {
            const auto fields = description_fields(tok);
            write_line(description_reply_line(fields && description_ ? description_(*fields)
                                                                     : std::optional<aa::core::Result<void>>{}));
            return;
        }
        if (tok[0] == "daynight" && tok.size() == 2 && (tok[1] == "day" || tok[1] == "night")) {
            // Test-only: SetDayNight through the same hook as Alt+D/Alt+N (#221).
            write_line(day_night_reply_line(widget_.request_day_night(tok[1] == "night")));
            return;
        }
        if (settings_) {
            if (auto reply = settings_(tok)) {
                write_line(*reply);
                return;
            }
        }
        if (tok[0] == "quit" && tok.size() == 1) {
            write_line("{\"event\":\"ok\",\"cmd\":\"quit\"}");
            QApplication::quit();
            return;
        }
        write_line("{\"event\":\"err\",\"cmd\":\"unknown\"}");
    }

    static bool request_id_ok(const std::string& id) {
        if (id.empty() || id.size() > 32) {
            return false;
        }
        for (const char c : id) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_' || c == '-';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    static std::vector<std::string> split(const std::string& line) {
        std::vector<std::string> tok;
        std::string cur;
        for (const char c : line) {
            if (c == ' ' || c == '\t' || c == '\r') {
                if (!cur.empty()) {
                    tok.push_back(cur);
                    cur.clear();
                }
            } else {
                cur += c;
            }
        }
        if (!cur.empty()) {
            tok.push_back(cur);
        }
        return tok;
    }

    void drain() {
        std::array<char, 256> chunk{};
        for (;;) {
            const ssize_t n = ::read(0, chunk.data(), chunk.size());
            if (n <= 0) {
                break;
            }
            buffer_.append(chunk.data(), static_cast<std::size_t>(n));
        }
        std::size_t cut = 0;
        for (;;) {
            const auto nl = buffer_.find('\n', cut);
            if (nl == std::string::npos) {
                break;
            }
            std::string line = buffer_.substr(cut, nl - cut);
            cut = nl + 1;
            if (line.size() > kMaxLine) {
                write_line("{\"event\":\"err\",\"cmd\":\"oversize\"}");
                continue;
            }
            dispatch(line);
        }
        if (cut > 0) {
            buffer_.erase(0, cut);
        }
        if (buffer_.size() > kMaxLine) {
            buffer_.clear();
            write_line("{\"event\":\"err\",\"cmd\":\"oversize\"}");
        }
    }

    qt_adapter::ProjectionWidget& widget_;
    StatusProbe probe_{};
    TelemetryWriter* writer_{nullptr};
    DescriptionHook description_{};
    SettingsHook settings_{};
    QTimer poll_{};
    std::string buffer_{};
};

} // namespace aa::display::testcontrol
