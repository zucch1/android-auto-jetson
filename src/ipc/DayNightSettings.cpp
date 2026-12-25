// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/StateFile.hpp>

#include <utility>

namespace aa::ipc {
namespace {
constexpr std::size_t kMaxFileBytes = 64;
} // namespace

DayNightSettings::DayNightSettings(std::optional<std::filesystem::path> file) {
    if (file) writer_.emplace(std::move(*file));
}

std::optional<DayNightSettings::Mode> DayNightSettings::parse(std::string_view mode) noexcept {
    if (mode == "day") return Mode::day;
    if (mode == "night") return Mode::night;
    return std::nullopt;
}

std::string_view DayNightSettings::to_string(Mode mode) noexcept {
    return mode == Mode::night ? "night" : "day";
}

void DayNightSettings::set_default(Mode mode) {
    std::lock_guard lock{mutex_};
    if (!chosen_) mode_ = mode;
}

core::Result<void> DayNightSettings::load() {
    if (!writer_) return {};
    const auto read = read_state_file(writer_->file(), kMaxFileBytes);
    if (!read) return read.error();
    if (!read.value()) return {};
    // One line: "mode=day\n" or "mode=night\n".
    std::string_view text{*read.value()};
    constexpr std::string_view kPrefix = "mode=";
    if (text.size() < kPrefix.size() + 1 || text.substr(0, kPrefix.size()) != kPrefix || text.back() != '\n') {
        return Error{ErrorCode::config_invalid};
    }
    const auto parsed = parse(text.substr(kPrefix.size(), text.size() - kPrefix.size() - 1));
    if (!parsed) return Error{ErrorCode::config_invalid};
    std::lock_guard lock{mutex_};
    mode_ = *parsed;
    chosen_ = true;
    ++generation_;
    return {};
}

core::Result<void> DayNightSettings::set(std::string_view mode) {
    const auto parsed = parse(mode);
    if (!parsed) return Error{ErrorCode::invalid_argument};
    // Saves are serialized with the update so the file ends up with the mode
    // readers see.
    std::lock_guard setting{set_mutex_};
    core::Result<void> written{};
    if (writer_) {
        written = writer_->save("mode=" + std::string{to_string(*parsed)} + "\n");
        if (!written && written.error().code() != ErrorCode::trust_store_not_durable) return written;
    }
    std::lock_guard lock{mutex_};
    mode_ = *parsed;
    chosen_ = true;
    ++generation_;
    return written;
}

std::map<std::string, std::string> DayNightSettings::status() const {
    std::lock_guard lock{mutex_};
    std::map<std::string, std::string> out{{"mode", std::string{to_string(mode_)}},
                                           {"takes_effect", "live"},
                                           {"source", chosen_ ? "consumer" : "default"}};
    if (writer_) out.emplace("save", std::string{ipc::to_string(writer_->state())});
    return out;
}

DayNightSettings::Mode DayNightSettings::mode() const {
    std::lock_guard lock{mutex_};
    return mode_;
}

std::uint64_t DayNightSettings::generation() const {
    std::lock_guard lock{mutex_};
    return generation_;
}

std::optional<bool> DayNightSettings::take(std::uint64_t& seen) const {
    std::lock_guard lock{mutex_};
    if (generation_ == seen) return std::nullopt;
    seen = generation_;
    return mode_ == Mode::night;
}

} // namespace aa::ipc
