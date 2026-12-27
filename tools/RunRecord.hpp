// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What became of the sound, pictures and input of a receiver process's last
// run, for retire-receiver (docs/installation-modes.md). `open` before the
// first sound output or socket, `closed` with the totals after the last one.
//
// The disk can stall for seconds or be full (#90), and projection starts all
// the same: the disk is read and written on other threads, and open() waits for
// it at most kOpenWait. A second file in the runtime directory, which is
// memory, names the run that started last, so an older record left by a disk
// that took no write is never mistaken for this run's.

#include <aa/audio/AudioRouter.hpp>
#include <aa/ipc/StateFile.hpp>
#include <aa/trust/Store.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace aa::tools {

struct RunTotals final {
    audio::RouterStats sound{};
    std::uint64_t pictures_dropped{};
    std::uint64_t input_dropped{};
    bool tail_known{true}; // every sound output played what it had taken
    bool complete{true};   // false: a sound worker never ended, so its counts are missing

    void add_sound(const std::optional<audio::AudioAccount>& account) {
        if (!account) {
            complete = false;
            return;
        }
        sound.frames_decoded += account->stats.frames_decoded;
        sound.frames_stretched += account->stats.frames_stretched;
        sound.frames_retained += account->stats.frames_retained;
        sound.frames_trimmed += account->stats.frames_trimmed;
        sound.frames_compressed += account->stats.frames_compressed;
        sound.frames_discarded += account->stats.frames_discarded;
        sound.chunks_undecoded += account->stats.chunks_undecoded;
        tail_known = tail_known && account->tail_known;
    }
};

// Where the installation's receiver names its last run of this boot. Empty for
// any other store (a bench, a test): those runs are not the installation's.
[[nodiscard]] inline std::filesystem::path installed_run_marker(const std::filesystem::path& store_file,
                                                                std::string_view kind) {
    const auto installed = trust::ApprovedPhoneStore::default_path();
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (!installed || !runtime || *runtime != '/' ||
        installed.value().lexically_normal() != store_file.lexically_normal()) {
        return {};
    }
    return std::filesystem::path{runtime} / ("aa-last-run-" + std::string{kind});
}

// What `read` returns within `wait`. nullopt: the disk is stalled, and the read
// is left behind on its own thread.
template <class Value>
[[nodiscard]] std::optional<Value> read_within(std::chrono::milliseconds wait, std::function<Value()> read) {
    auto promise = std::make_shared<std::promise<Value>>();
    auto value = promise->get_future();
    std::thread{[promise, read = std::move(read)] { promise->set_value(read()); }}.detach();
    if (value.wait_for(wait) != std::future_status::ready) return std::nullopt;
    return value.get();
}

class RunRecord final {
  public:
    static constexpr std::chrono::milliseconds kOpenWait{250};
    static constexpr std::chrono::milliseconds kExitWait{10'000};

    // `kind`: wireless (the supervisor too) or wired (its worker too).
    // `exit_wait`: how long the end of the process may wait for the disk.
    RunRecord(const std::filesystem::path& store_file, std::string_view kind,
              std::chrono::milliseconds exit_wait, std::filesystem::path marker = {})
        : writer_(std::make_unique<ipc::StateFileWriter>(
              store_file.parent_path() / ("last-run-" + std::string{kind}), kOpenWait)),
          marker_(std::move(marker)), exit_wait_(exit_wait) {}
    RunRecord(const RunRecord&) = delete;
    RunRecord& operator=(const RunRecord&) = delete;
    ~RunRecord() {
        const auto until = std::chrono::steady_clock::now() + exit_wait_;
        while (writer_->state() == ipc::SaveState::pending && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        const auto state = writer_->state();
        if (state != ipc::SaveState::saved) {
            std::fprintf(stderr, "run record: %s\n", std::string{ipc::to_string(state)}.c_str());
        }
        // Its thread still waits for the disk, and its destructor would too: the
        // process ends without it.
        if (state == ipc::SaveState::pending) (void)writer_.release();
    }

    void open() {
        const auto until = std::chrono::steady_clock::now() + kOpenWait; // reading and writing together
        if (run_.empty()) {
            std::ifstream{"/proc/sys/kernel/random/boot_id"} >> boot_;
            lost_ = lost_before();
        } else if (open_) {
            ++lost_;
        }
        open_ = true;
        std::random_device device;
        char run[17];
        std::snprintf(run, sizeof run, "%08x%08x", static_cast<unsigned>(device()), static_cast<unsigned>(device()));
        run_ = run;
        if (!marker_.empty()) std::ofstream{marker_, std::ios::trunc} << run_ << '\n';
        writer_->set_patience(std::max(std::chrono::milliseconds{0},
                                       std::chrono::duration_cast<std::chrono::milliseconds>(
                                           until - std::chrono::steady_clock::now())));
        if (const auto saved = writer_->save(head("open")); !saved) {
            std::fprintf(stderr, "run record: not written (%s)\n", std::string{to_string(saved.error().code())}.c_str());
        }
    }

    // Never waits for the disk. Without complete totals the record stays open.
    void close(const RunTotals& totals) {
        if (!open_ || !totals.complete) return;
        open_ = false;
        std::ostringstream text;
        text << head("closed") << "sound_tail " << (totals.tail_known ? "played" : "unknown")
             << "\nsound_decoded " << totals.sound.frames_decoded
             << "\nsound_stretched " << totals.sound.frames_stretched
             << "\nsound_handed_over " << totals.sound.frames_retained
             << "\nsound_trimmed " << totals.sound.frames_trimmed
             << "\nsound_compressed " << totals.sound.frames_compressed
             << "\nsound_discarded " << totals.sound.frames_discarded
             << "\nsound_packets_undecoded " << totals.sound.chunks_undecoded
             << "\npictures_dropped " << totals.pictures_dropped
             << "\ninput_dropped " << totals.input_dropped << '\n';
        writer_->set_patience(std::chrono::milliseconds{0});
        (void)writer_->save(text.str()); // the destructor reports how it ended
    }

  private:
    // Runs of this boot, before this process, that left no totals.
    [[nodiscard]] std::uint64_t lost_before() const {
        std::string marked;
        if (!marker_.empty()) std::ifstream{marker_} >> marked;
        const auto read = read_within<core::Result<std::optional<std::string>>>(
            kOpenWait, [file = writer_->file()] { return ipc::read_state_file(file, 4096); });
        if (!read || !*read) return 1; // nobody knows, so at least one
        const auto& stored = *read;
        std::map<std::string, std::string> last;
        if (stored.value()) {
            std::istringstream lines{*stored.value()};
            for (std::string key, value; lines >> key >> value;) last[key] = value;
        }
        std::uint64_t lost = !marked.empty() && marked != last["run"] ? 1 : 0; // it could not write at all
        if (last["boot"] == boot_) {
            lost += std::strtoull(last["lost_runs"].c_str(), nullptr, 10) + (last["state"] == "closed" ? 0 : 1);
        }
        return lost;
    }

    [[nodiscard]] std::string head(std::string_view state) const {
        return "version 1\nstate " + std::string{state} + "\nboot " + boot_ + "\nrun " + run_ +
               "\nlost_runs " + std::to_string(lost_) + "\n";
    }

    std::unique_ptr<ipc::StateFileWriter> writer_;
    const std::filesystem::path marker_;
    const std::chrono::milliseconds exit_wait_;
    std::string boot_;
    std::string run_;
    std::uint64_t lost_{};
    bool open_{};
};

// One run of a record, from its first sound output or socket to its last.
struct RecordedRun final {
    RunRecord& record;
    RunTotals totals{};
    explicit RecordedRun(RunRecord& owner) : record(owner) { record.open(); }
    RecordedRun(const RecordedRun&) = delete;
    RecordedRun& operator=(const RecordedRun&) = delete;
    ~RecordedRun() { record.close(totals); }
};

} // namespace aa::tools
