// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Result.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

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

// Where the last accepted value of a settings file stands (`save` in the
// settings getters, contract 1.28.0).
enum class SaveState : std::uint8_t {
    saved,       // on disk, or nothing accepted since the start
    pending,     // accepted, still being written
    failed,      // a late write failed: the file holds an older value
    not_durable, // written, but the directory sync failed
};
[[nodiscard]] std::string_view to_string(SaveState state) noexcept;

// Writes one settings file on its own thread, so a disk that stalls in fsync
// holds a D-Bus setter for at most `patience` (#392). Each save() carries the
// whole file, so a queued write is replaced by a newer one and the newest
// accepted value always reaches the disk last. The destructor finishes the
// writes that are left.
//
// One caller at a time may save() or flush(); state() and take_failure() may be
// called from any thread.
class StateFileWriter final {
public:
    static constexpr std::chrono::milliseconds kPatience{250};

    explicit StateFileWriter(std::filesystem::path file, std::chrono::milliseconds patience = kPatience);
    ~StateFileWriter();
    StateFileWriter(const StateFileWriter&) = delete;
    StateFileWriter& operator=(const StateFileWriter&) = delete;

    // For tests that check a write's own result however slow the disk is. Not
    // while save() runs.
    void set_patience(std::chrono::milliseconds patience) noexcept { patience_ = patience; }
    [[nodiscard]] const std::filesystem::path& file() const noexcept { return file_; }
    // The write's own result when it ends within the patience. Otherwise, or
    // when an earlier write is still unfinished, success: the caller applies the
    // value and state() reports how the write ends. The errors are those of
    // write_state_file: after transport_io the caller keeps its older value.
    [[nodiscard]] core::Result<void> save(std::string data);
    [[nodiscard]] SaveState state() const;
    // True once after a write that save() had already accepted went wrong and no
    // newer write repaired it.
    [[nodiscard]] bool take_failure();
    // Waits for the writes that are left. Fails if the last accepted value is
    // not safely on disk.
    [[nodiscard]] core::Result<void> flush();

private:
    void run();

    const std::filesystem::path file_;
    std::chrono::milliseconds patience_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<std::string> queued_;
    bool writing_{};
    bool caller_waits_{};  // for the write in progress or queued
    std::optional<core::Result<void>> result_;  // for that caller
    SaveState state_{SaveState::saved};
    bool failure_{};
    bool stop_{};
    std::thread thread_;  // started by the first save()
};

} // namespace aa::ipc
