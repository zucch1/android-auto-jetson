// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Result.hpp>
#include <aa/ipc/IdrRecovery.hpp>
#include <aa/ipc/StateFile.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace aa::ipc {

// Runtime settings (#221, contract 1.11.0, extended capability
// `settings.runtime`): the operator flags of the packaged supervisor that are
// safe for the active registered consumer to change. Each setting is typed,
// validated and bounded, belongs to one transport or to both, and says when a
// change takes effect:
//
//   wireless.diagnostics       on|off              live
//   wireless.idr_recovery      auto|nudge|transition live (next recovery step)
//   wireless.video_pacing      on|off              next_projection
//   wireless.video_delay_ms    match|0..180        next_projection
//   wireless.video_max_unacked 1..8                next_projection
//   wired.idr_recovery         auto|nudge|transition live (forwarded to the worker)
//   wired.video_pacing         on|off              next_session
//   wired.video_delay_ms       match|0..180        next_session
//   driving_limits             on|off              next_projection (both, 1.29.0, #431)
//
// `next_projection`: the wireless media pipeline reads the value when it
// starts (StartProjection, a transport switch, or ApplySettingsNow's
// controlled restart); a phone that reconnects inside the same projection
// keeps the old value. `next_session`: the wired worker reads it at launch,
// once per wired phone session. ApplySettingsNow brings every non-live change
// into the running projection with one controlled restart (apply_class
// `reconnect`).
//
// The operator flags stay the defaults (source `default`); a consumer value
// replaces one (source `consumer`) until ResetRuntimeSetting. Audio settings
// are deliberately absent (infotainment owns audio, #221 owner decision
// pending). Thread-safe; with a file the choices persist across restarts.
class RuntimeSettings final {
public:
    enum class Transport : std::uint8_t { wired, wireless };

    // Operator values of the supervisor's own flags (wireless) and the wired
    // worker's built-in defaults (the supervisor passes it none of these).
    struct Defaults final {
        bool wireless_diagnostics{};
        IdrRecoveryStrategy wireless_idr_recovery{IdrRecoveryStrategy::auto_escalate};
        bool wireless_video_pacing{true};
        std::optional<std::int64_t> wireless_video_delay_ms{};  // absent: match
        std::uint32_t wireless_video_max_unacked{4};
        // For validation only: a fixed video hold > 0 needs a playout buffer.
        std::int64_t wireless_audio_playout_ms{120};
        IdrRecoveryStrategy wired_idr_recovery{IdrRecoveryStrategy::auto_escalate};
        bool wired_video_pacing{false};
        std::optional<std::int64_t> wired_video_delay_ms{};
        std::int64_t wired_audio_playout_ms{60};
        bool driving_limits{};  // both transports
    };

    static constexpr std::int64_t kMaxVideoDelayMs = 180;
    static constexpr std::uint32_t kMaxVideoCreditWindow = 8;

    explicit RuntimeSettings(Defaults defaults, std::optional<std::filesystem::path> file = std::nullopt);

    // Reads the saved choices. A malformed file is refused (config_invalid)
    // and ignored: every setting stays at its default. A saved value that the
    // current operator flags do not allow is kept and reported not_applicable.
    [[nodiscard]] core::Result<void> load();
    // invalid_argument: unknown name or a value outside the setting's type or
    // bounds (nothing changes). transport_io: not saved, nothing changed.
    // trust_store_not_durable: saved and applied, directory sync failed.
    // On a stalled disk it succeeds before the save ends (StateFileWriter).
    [[nodiscard]] core::Result<void> set(std::string_view name, std::string_view value);
    // Back to the operator default. invalid_argument: unknown name.
    [[nodiscard]] core::Result<void> reset(std::string_view name);
    // One row per setting (GetRuntimeSettings), in a fixed order.
    [[nodiscard]] std::vector<std::map<std::string, std::string>> rows() const;

    // Where the saved choices stand on disk (StateFileWriter); null without a file.
    [[nodiscard]] StateFileWriter* writer() noexcept { return writer_ ? &*writer_ : nullptr; }

    // Effective values (the consumer's applicable choice, else the default).
    [[nodiscard]] bool diagnostics() const;
    [[nodiscard]] IdrRecoveryStrategy idr_recovery(Transport) const;
    [[nodiscard]] bool video_pacing(Transport) const;
    [[nodiscard]] std::optional<std::int64_t> video_delay_ms(Transport) const;
    [[nodiscard]] std::uint32_t video_max_unacked() const;
    // Android Auto's own limits on typing and scrolling while driving (#431).
    [[nodiscard]] bool driving_limits() const;
    // The wired worker's launch arguments: the consumer's applicable wired
    // choices, and driving_limits when it is on, whoever chose it (none while
    // every one of those is at the worker's default).
    [[nodiscard]] std::vector<std::string> wired_worker_arguments() const;

    // Bumped by every accepted set() or reset() and by load().
    [[nodiscard]] std::uint64_t generation() const;
    // Called on the setter's thread after every accepted change.
    void set_observer(std::function<void()> observer);

    // ApplySettingsNow (#221): the session that started on `transport`
    // records the values it read; restart_pending() is true while a
    // non-live setting of that transport differs from them.
    void begin_session(Transport transport);
    void end_session();
    [[nodiscard]] bool restart_pending() const;
    // Bumped by every begin_session(): a controlled restart that ran without
    // a phone session is done once the new run has read its values.
    [[nodiscard]] std::uint64_t session_generation() const;

private:
    struct Spec;
    static constexpr std::size_t kCount = 9;
    [[nodiscard]] static const Spec* table() noexcept;
    [[nodiscard]] static const Spec* find(std::string_view name) noexcept;
    [[nodiscard]] bool applicable(const Spec&, std::string_view value) const;
    [[nodiscard]] std::string effective_locked(const Spec&) const;
    [[nodiscard]] std::map<std::string, std::string> session_values_locked(Transport) const;
    // set() and reset(): save the choices with `name` set to `value`, or
    // without it, then make them current.
    [[nodiscard]] core::Result<void> replace(std::string_view name, std::optional<std::string_view> value);
    void changed();

    const Defaults defaults_;
    std::optional<StateFileWriter> writer_;
    std::mutex set_mutex_;  // one set() or reset() at a time; readers never wait for the disk
    mutable std::mutex mutex_;
    std::map<std::string, std::string> chosen_{};
    std::uint64_t generation_{};
    std::function<void()> observer_{};
    std::optional<Transport> session_transport_{};
    std::map<std::string, std::string> session_values_{};
    std::uint64_t session_generation_{};
};

} // namespace aa::ipc
