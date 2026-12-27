// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/RuntimeSettings.hpp>
#include <aa/ipc/StateFile.hpp>

#include <array>
#include <utility>

namespace aa::ipc {
namespace {
constexpr std::size_t kMaxFileBytes = 1024;

enum class Kind : std::uint8_t { choice, integer, match_or_integer };

// Canonical unsigned decimal only: digits, no sign, no leading zero (except
// "0" itself), so every accepted value is exactly what the wired worker's
// unsigned flag parser accepts and one number has one spelling (review of
// #364: "-0" passed here and made the worker exit 2; "04" made a spurious
// pending restart).
[[nodiscard]] std::optional<std::int64_t> parse_number(std::string_view value, std::int64_t min,
                                                      std::int64_t max) noexcept {
    if (value.empty() || value.size() > 4 || (value.size() > 1 && value.front() == '0')) return std::nullopt;
    std::int64_t number{};
    for (const char c : value) {
        if (c < '0' || c > '9') return std::nullopt;
        number = number * 10 + (c - '0');
    }
    if (number < min || number > max) return std::nullopt;
    return number;
}

[[nodiscard]] std::string on_off(bool value) { return value ? "on" : "off"; }
[[nodiscard]] std::string delay_text(const std::optional<std::int64_t>& delay) {
    return delay ? std::to_string(*delay) : std::string{"match"};
}
} // namespace

struct RuntimeSettings::Spec final {
    std::string_view name;
    std::optional<Transport> transport;  // absent: both
    Kind kind;
    std::string_view choices;  // comma-separated, Kind::choice
    std::int64_t min;
    std::int64_t max;
    bool live;
    std::string_view takes_effect;
    std::string_view worker_flag;  // wired worker argument, wired only
    std::string (*default_value)(const Defaults&);

    [[nodiscard]] bool applies_to(Transport used) const noexcept { return !transport || *transport == used; }
};

namespace {
constexpr std::string_view kIdrChoices = "auto,nudge,transition";
constexpr std::string_view kOnOff = "on,off";

[[nodiscard]] bool in_choices(std::string_view choices, std::string_view value) noexcept {
    while (!choices.empty()) {
        const auto comma = choices.find(',');
        if (choices.substr(0, comma) == value) return true;
        if (comma == std::string_view::npos) break;
        choices.remove_prefix(comma + 1);
    }
    return false;
}
} // namespace

const RuntimeSettings::Spec* RuntimeSettings::table() noexcept {
    static const std::array<Spec, kCount> kSpecs{{
        {"wireless.diagnostics", Transport::wireless, Kind::choice, kOnOff, 0, 0, true, "live", {},
         [](const Defaults& d) { return on_off(d.wireless_diagnostics); }},
        {"wireless.idr_recovery", Transport::wireless, Kind::choice, kIdrChoices, 0, 0, true, "live", {},
         [](const Defaults& d) { return std::string{idr_recovery_strategy_name(d.wireless_idr_recovery)}; }},
        {"wireless.video_pacing", Transport::wireless, Kind::choice, kOnOff, 0, 0, false, "next_projection", {},
         [](const Defaults& d) { return on_off(d.wireless_video_pacing); }},
        {"wireless.video_delay_ms", Transport::wireless, Kind::match_or_integer, {}, 0, kMaxVideoDelayMs, false,
         "next_projection", {}, [](const Defaults& d) { return delay_text(d.wireless_video_delay_ms); }},
        {"wireless.video_max_unacked", Transport::wireless, Kind::integer, {}, 1, kMaxVideoCreditWindow, false,
         "next_projection", {}, [](const Defaults& d) { return std::to_string(d.wireless_video_max_unacked); }},
        {"wired.idr_recovery", Transport::wired, Kind::choice, kIdrChoices, 0, 0, true, "live", "--idr-recovery",
         [](const Defaults& d) { return std::string{idr_recovery_strategy_name(d.wired_idr_recovery)}; }},
        {"wired.video_pacing", Transport::wired, Kind::choice, kOnOff, 0, 0, false, "next_session",
         "--video-pacing", [](const Defaults& d) { return on_off(d.wired_video_pacing); }},
        {"wired.video_delay_ms", Transport::wired, Kind::match_or_integer, {}, 0, kMaxVideoDelayMs, false,
         "next_session", "--video-delay-ms", [](const Defaults& d) { return delay_text(d.wired_video_delay_ms); }},
        {"driving_limits", std::nullopt, Kind::choice, kOnOff, 0, 0, false, "next_projection", "--driving-limits",
         [](const Defaults& d) { return on_off(d.driving_limits); }},
    }};
    return kSpecs.data();
}

const RuntimeSettings::Spec* RuntimeSettings::find(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kCount; ++i) {
        if (table()[i].name == name) return &table()[i];
    }
    return nullptr;
}

namespace {
// The value is well-formed for the setting's type and bounds.
[[nodiscard]] bool well_formed(Kind kind, std::string_view choices, std::int64_t min, std::int64_t max,
                               std::string_view value) noexcept {
    switch (kind) {
    case Kind::choice: return in_choices(choices, value);
    case Kind::integer: return parse_number(value, min, max).has_value();
    case Kind::match_or_integer: return value == "match" || parse_number(value, min, max).has_value();
    }
    return false;
}
} // namespace

RuntimeSettings::RuntimeSettings(Defaults defaults, std::optional<std::filesystem::path> file)
    : defaults_(defaults) {
    if (file) writer_.emplace(std::move(*file));
}

bool RuntimeSettings::applicable(const Spec& spec, std::string_view value) const {
    if (spec.kind != Kind::match_or_integer || value == "match") return true;
    // A fixed video hold without a playout buffer only skews A/V
    // (validate_playout_options): needs the transport's audio playout > 0.
    const auto delay = parse_number(value, spec.min, spec.max);
    if (!delay || *delay == 0) return true;
    const auto playout = spec.transport == Transport::wireless ? defaults_.wireless_audio_playout_ms
                                                               : defaults_.wired_audio_playout_ms;
    return playout > 0;
}

std::string RuntimeSettings::effective_locked(const Spec& spec) const {
    if (const auto it = chosen_.find(std::string{spec.name});
        it != chosen_.end() && applicable(spec, it->second)) {
        return it->second;
    }
    return spec.default_value(defaults_);
}

core::Result<void> RuntimeSettings::load() {
    if (!writer_) return {};
    const auto read = read_state_file(writer_->file(), kMaxFileBytes);
    if (!read) return read.error();
    if (!read.value()) return {};
    // Lines "name=value\n", each known name at most once.
    std::map<std::string, std::string> parsed;
    std::string_view text{*read.value()};
    while (!text.empty()) {
        const auto newline = text.find('\n');
        if (newline == std::string_view::npos) return Error{ErrorCode::config_invalid};
        const auto line = text.substr(0, newline);
        text.remove_prefix(newline + 1);
        const auto equals = line.find('=');
        if (equals == std::string_view::npos) return Error{ErrorCode::config_invalid};
        const auto name = line.substr(0, equals);
        const auto value = line.substr(equals + 1);
        const auto* spec = find(name);
        if (!spec || !well_formed(spec->kind, spec->choices, spec->min, spec->max, value) ||
            !parsed.emplace(std::string{name}, std::string{value}).second) {
            return Error{ErrorCode::config_invalid};
        }
    }
    {
        std::lock_guard lock{mutex_};
        chosen_ = std::move(parsed);
        ++generation_;
    }
    changed();
    return {};
}

core::Result<void> RuntimeSettings::set(std::string_view name, std::string_view value) {
    const auto* spec = find(name);
    // A value the operator's flags make unsafe is refused, not saved.
    if (!spec || !well_formed(spec->kind, spec->choices, spec->min, spec->max, value) || !applicable(*spec, value)) {
        return Error{ErrorCode::invalid_argument};
    }
    return replace(name, value);
}

core::Result<void> RuntimeSettings::reset(std::string_view name) {
    if (!find(name)) return Error{ErrorCode::invalid_argument};
    return replace(name, std::nullopt);
}

core::Result<void> RuntimeSettings::replace(std::string_view name, std::optional<std::string_view> value) {
    core::Result<void> written{};
    {
        std::lock_guard setting{set_mutex_};
        std::map<std::string, std::string> next;
        {
            std::lock_guard lock{mutex_};
            next = chosen_;
        }
        if (value) {
            next[std::string{name}] = std::string{*value};
        } else {
            next.erase(std::string{name});
        }
        if (writer_) {
            std::string data;
            for (const auto& [key, saved] : next) data += key + "=" + saved + "\n";
            written = writer_->save(std::move(data));
            if (!written && written.error().code() != ErrorCode::trust_store_not_durable) return written;
        }
        std::lock_guard lock{mutex_};
        chosen_ = std::move(next);
        ++generation_;
    }
    changed();
    return written;
}

void RuntimeSettings::changed() {
    std::function<void()> observer;
    {
        std::lock_guard lock{mutex_};
        observer = observer_;
    }
    if (observer) observer();
}

void RuntimeSettings::set_observer(std::function<void()> observer) {
    std::lock_guard lock{mutex_};
    observer_ = std::move(observer);
}

std::vector<std::map<std::string, std::string>> RuntimeSettings::rows() const {
    std::lock_guard lock{mutex_};
    std::vector<std::map<std::string, std::string>> result;
    const auto save = writer_ ? to_string(writer_->state()) : std::string_view{};
    for (std::size_t i = 0; i < kCount; ++i) {
        const auto& spec = table()[i];
        std::map<std::string, std::string> row{
            {"name", std::string{spec.name}},
            {"transport", !spec.transport ? "both" : *spec.transport == Transport::wired ? "wired" : "wireless"},
            {"value", effective_locked(spec)},
            {"default", spec.default_value(defaults_)},
            {"takes_effect", std::string{spec.takes_effect}},
            {"apply_class", spec.live ? "live" : "reconnect"},
        };
        switch (spec.kind) {
        case Kind::choice:
            row.emplace("type", "choice");
            row.emplace("choices", std::string{spec.choices});
            break;
        case Kind::integer:
            row.emplace("type", "integer");
            break;
        case Kind::match_or_integer:
            row.emplace("type", "match_or_integer");
            row.emplace("choices", "match");
            break;
        }
        if (spec.kind != Kind::choice) {
            row.emplace("min", std::to_string(spec.min));
            row.emplace("max", std::to_string(spec.max));
        }
        const auto it = chosen_.find(std::string{spec.name});
        if (it == chosen_.end()) {
            row.emplace("source", "default");
        } else if (applicable(spec, it->second)) {
            row.emplace("source", "consumer");
        } else {
            row.emplace("source", "not_applicable");
            row.emplace("saved", it->second);
        }
        if (!spec.live && session_transport_ && spec.applies_to(*session_transport_)) {
            const auto running = session_values_.find(std::string{spec.name});
            row.emplace("pending", running != session_values_.end() && running->second != row["value"] ? "true"
                                                                                                          : "false");
        }
        // One file holds every choice, so each row reports the same state.
        if (writer_) row.emplace("save", std::string{save});
        result.push_back(std::move(row));
    }
    return result;
}

bool RuntimeSettings::diagnostics() const {
    std::lock_guard lock{mutex_};
    return effective_locked(*find("wireless.diagnostics")) == "on";
}

IdrRecoveryStrategy RuntimeSettings::idr_recovery(Transport transport) const {
    std::lock_guard lock{mutex_};
    const auto value =
        effective_locked(*find(transport == Transport::wired ? "wired.idr_recovery" : "wireless.idr_recovery"));
    IdrRecoveryStrategy strategy{IdrRecoveryStrategy::auto_escalate};
    (void)parse_idr_recovery_strategy(value, strategy);
    return strategy;
}

bool RuntimeSettings::video_pacing(Transport transport) const {
    std::lock_guard lock{mutex_};
    return effective_locked(
               *find(transport == Transport::wired ? "wired.video_pacing" : "wireless.video_pacing")) == "on";
}

std::optional<std::int64_t> RuntimeSettings::video_delay_ms(Transport transport) const {
    std::lock_guard lock{mutex_};
    const auto value = effective_locked(
        *find(transport == Transport::wired ? "wired.video_delay_ms" : "wireless.video_delay_ms"));
    if (value == "match") return std::nullopt;
    return parse_number(value, 0, kMaxVideoDelayMs);
}

std::uint32_t RuntimeSettings::video_max_unacked() const {
    std::lock_guard lock{mutex_};
    const auto number = parse_number(effective_locked(*find("wireless.video_max_unacked")), 1, kMaxVideoCreditWindow);
    return number ? static_cast<std::uint32_t>(*number) : defaults_.wireless_video_max_unacked;
}

bool RuntimeSettings::driving_limits() const {
    std::lock_guard lock{mutex_};
    return effective_locked(*find("driving_limits")) == "on";
}

std::vector<std::string> RuntimeSettings::wired_worker_arguments() const {
    std::lock_guard lock{mutex_};
    std::vector<std::string> arguments;
    for (std::size_t i = 0; i < kCount; ++i) {
        const auto& spec = table()[i];
        if (!spec.transport) {
            // The operator's flag is on the supervisor only, so the worker gets the value in effect.
            if (const auto value = effective_locked(spec); value != "off") {
                arguments.emplace_back(spec.worker_flag);
                arguments.push_back(value);
            }
            continue;
        }
        if (spec.transport != Transport::wired) continue;
        const auto it = chosen_.find(std::string{spec.name});
        if (it == chosen_.end() || !applicable(spec, it->second)) continue;
        arguments.emplace_back(spec.worker_flag);
        arguments.push_back(it->second);
    }
    return arguments;
}

std::uint64_t RuntimeSettings::generation() const {
    std::lock_guard lock{mutex_};
    return generation_;
}

std::map<std::string, std::string> RuntimeSettings::session_values_locked(Transport transport) const {
    std::map<std::string, std::string> values;
    for (std::size_t i = 0; i < kCount; ++i) {
        const auto& spec = table()[i];
        if (spec.applies_to(transport) && !spec.live) values.emplace(std::string{spec.name}, effective_locked(spec));
    }
    return values;
}

void RuntimeSettings::begin_session(Transport transport) {
    std::lock_guard lock{mutex_};
    session_transport_ = transport;
    session_values_ = session_values_locked(transport);
    ++session_generation_;
}

void RuntimeSettings::end_session() {
    std::lock_guard lock{mutex_};
    session_transport_.reset();
    session_values_.clear();
}

std::uint64_t RuntimeSettings::session_generation() const {
    std::lock_guard lock{mutex_};
    return session_generation_;
}

bool RuntimeSettings::restart_pending() const {
    std::lock_guard lock{mutex_};
    return session_transport_ && session_values_locked(*session_transport_) != session_values_;
}

} // namespace aa::ipc
