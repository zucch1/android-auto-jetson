// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/ipc/InputSocket.hpp>

#include <optional>

namespace aa::ipc {
// Private bench commands carried by the existing same-UID input socket.
// These codes are outside the Android keycode range and never advertised.
// `day` and `night` are retired (#343): the receiver refuses them and sends
// nothing; the reference display uses SetDayNight instead.
enum class TestVideoUiCommand : std::int32_t {
    full = 0x41550001, half, third, day, night
};

[[nodiscard]] inline std::optional<TestVideoUiCommand> test_video_ui_command(const InputEvent& event) {
    const auto* key = std::get_if<KeyEvent>(&event);
    if (!key || !key->pressed) { return std::nullopt; }
    switch (const auto command = static_cast<TestVideoUiCommand>(key->keycode)) {
    case TestVideoUiCommand::full:
    case TestVideoUiCommand::half:
    case TestVideoUiCommand::third:
    case TestVideoUiCommand::day:
    case TestVideoUiCommand::night: return command;
    }
    return std::nullopt;
}
} // namespace aa::ipc
