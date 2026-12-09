// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Result.hpp>

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace aa::ipc {

// Small receiver preference files in the state directory (video settings,
// display description). Reads refuse symlinks and non-regular files.
// nullopt: the file does not exist. config_invalid: `capacity` bytes or more.
[[nodiscard]] core::Result<std::optional<std::string>> read_state_file(const std::filesystem::path& file,
                                                                      std::size_t capacity);
// Atomic replace: write a temporary file, fsync, rename, fsync the directory.
// transport_io: nothing was replaced. trust_store_not_durable: the new content
// is in place but the directory sync failed.
[[nodiscard]] core::Result<void> write_state_file(const std::filesystem::path& file, std::string_view data);

} // namespace aa::ipc
