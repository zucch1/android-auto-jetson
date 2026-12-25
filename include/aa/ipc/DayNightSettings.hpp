// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Result.hpp>
#include <aa/ipc/StateFile.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace aa::ipc {

// The consumer's day/night choice (#221, #343): the value of the manual
// night-mode sensor (sensor type 10) the receiver reports to the phone.
// The phone re-themes itself live from it (A26, 2026-12-09: Maps within 4 s,
// no picture loss), so a change is sent to a running session at once and is
// the first night-mode report of every later session. It replaces the
// UpdateUiConfig `ui_theme` field, which stalls video (#343).
//
// Modes: `day` and `night`. There is no `auto`: the receiver has no light
// sensor, clock policy or vehicle signal yet (#86 phase 5, #269); the
// infotainment host owns those and sets the mode.
//
// Thread-safe: the D-Bus dispatcher sets it and the session thread reads it.
// With a file the choice persists across restarts (packaged supervisor);
// without one it lasts for the process (standalone wired receiver).
class DayNightSettings final {
public:
    enum class Mode : std::uint8_t { day, night };

    explicit DayNightSettings(std::optional<std::filesystem::path> file = std::nullopt);

    // The operator's mode (the standalone wired receiver's --night-mode),
    // reported while no consumer has chosen: source stays `default`. Call it
    // before the bus starts; it does not move the generation.
    void set_default(Mode mode);
    // Reads the saved choice. A malformed file is refused (config_invalid)
    // and ignored: the mode stays the default.
    [[nodiscard]] core::Result<void> load();
    // `day` or `night`; anything else is invalid_argument and changes
    // nothing. transport_io: the file could not be written, nothing changed.
    // trust_store_not_durable: saved and applied, but the directory sync
    // failed. On a stalled disk it succeeds before the save ends
    // (StateFileWriter). Readers see only the latest accepted value (take()
    // coalesces pending calls); a call with the current mode re-arms delivery.
    [[nodiscard]] core::Result<void> set(std::string_view mode);
    // mode (day|night), takes_effect (live), source (default|consumer), and
    // with a file: save (SaveState).
    [[nodiscard]] std::map<std::string, std::string> status() const;

    // Where the saved choice stands on disk (StateFileWriter); null without a file.
    [[nodiscard]] StateFileWriter* writer() noexcept { return writer_ ? &*writer_ : nullptr; }
    [[nodiscard]] Mode mode() const;
    [[nodiscard]] bool night() const { return mode() == Mode::night; }
    // Bumped by every accepted set().
    [[nodiscard]] std::uint64_t generation() const;
    // The current night value when the generation moved past `seen`, which is
    // then updated; nullopt otherwise. Each reader keeps its own `seen`.
    [[nodiscard]] std::optional<bool> take(std::uint64_t& seen) const;

    [[nodiscard]] static std::optional<Mode> parse(std::string_view mode) noexcept;
    [[nodiscard]] static std::string_view to_string(Mode mode) noexcept;

private:
    std::optional<StateFileWriter> writer_;
    std::mutex set_mutex_;  // one set() at a time; readers never wait for the disk
    mutable std::mutex mutex_;
    Mode mode_{Mode::day};
    bool chosen_{};
    std::uint64_t generation_{};
};

} // namespace aa::ipc
