// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace aa::diagnostics {

// #85 PR 7 (docs/gpu-video.md §12): opt-in pacing evidence, isolated from
// every qualification output. Records go to their own file through their own
// bounded ring and writer thread; nothing is shared with stdout, the receiver's
// media log or the display's TelemetryWriter.
//
// push() copies a trivially copyable record into a preallocated ring under a
// short lock (no I/O, no allocation, no formatting) and never waits for the
// file: when the ring is full the record is dropped and counted. The writer
// thread formats and writes in batches. On destruction it drains the ring and
// ends the file with {"event":"pacing_log_end","dropped":N,"io_errors":M}, so a
// reader knows the file is whole and what it lost. io_errors counts records
// whose write failed and failed flushes (whose buffered records are lost too);
// it is sticky: a later write that succeeds does not clear it, and a reader
// treats any non-zero value as an incomplete file.
template <typename Record>
class RecordFileLog final {
    static_assert(std::is_trivially_copyable_v<Record>, "records are copied without allocation");

public:
    using Format = std::string (*)(const Record&);

    // nullptr when the file cannot be opened.
    static std::unique_ptr<RecordFileLog> open(const std::string& path, Format format,
                                               std::size_t capacity = 4096) {
        std::FILE* file = std::fopen(path.c_str(), "w");
        if (file == nullptr) { return nullptr; }
        return adopt(file, format, capacity);
    }

    // Takes ownership of an open stream (test seam: a stream whose writes fail).
    static std::unique_ptr<RecordFileLog> adopt(std::FILE* file, Format format, std::size_t capacity = 4096) {
        if (file == nullptr) { return nullptr; }
        return std::unique_ptr<RecordFileLog>(new RecordFileLog(file, format, capacity == 0 ? 1 : capacity));
    }

    ~RecordFileLog() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        ready_.notify_one();
        if (writer_.joinable()) { writer_.join(); }
        std::fclose(file_);
    }

    RecordFileLog(const RecordFileLog&) = delete;
    RecordFileLog& operator=(const RecordFileLog&) = delete;
    RecordFileLog(RecordFileLog&&) = delete;
    RecordFileLog& operator=(RecordFileLog&&) = delete;

    // False when the record was dropped (ring full, or closing).
    bool push(const Record& record) noexcept {
        {
            std::lock_guard lock(mutex_);
            if (stop_ || count_ == ring_.size()) {
                ++dropped_;
                return false;
            }
            ring_[(head_ + count_) % ring_.size()] = record;
            ++count_;
        }
        ready_.notify_one();
        return true;
    }

    // Records the owner lost before they could be pushed (#282: gpu_upload
    // reports lost in the handoff, publications evicted unresolved). They
    // count in `dropped`, so the file never looks complete without them.
    void count_lost(std::uint64_t lost) noexcept {
        std::lock_guard lock(mutex_);
        dropped_ += lost;
    }

    [[nodiscard]] std::uint64_t dropped() const {
        std::lock_guard lock(mutex_);
        return dropped_;
    }

    [[nodiscard]] std::uint64_t io_errors() const {
        std::lock_guard lock(mutex_);
        return io_errors_;
    }

    // Test seam: waits until every pushed record has been written and flushed.
    void flush() {
        std::unique_lock lock(mutex_);
        written_.wait(lock, [&] { return count_ == 0 && !writing_; });
    }

private:
    RecordFileLog(std::FILE* file, Format format, std::size_t capacity)
        : file_(file), format_(format), ring_(capacity), batch_(capacity) {
        writer_ = std::thread([this] { run(); });
    }

    void run() {
        for (;;) {
            std::size_t taken = 0;
            bool stopping = false;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [&] { return stop_ || count_ > 0; });
                for (; taken < count_; ++taken) { batch_[taken] = ring_[(head_ + taken) % ring_.size()]; }
                head_ = (head_ + taken) % ring_.size();
                count_ = 0;
                writing_ = taken > 0;
                stopping = stop_;
            }
            std::uint64_t failed = 0;
            for (std::size_t i = 0; i < taken; ++i) {
                const std::string line = format_(batch_[i]);
                if (std::fputs(line.c_str(), file_) == EOF) { ++failed; }
            }
            if (std::fflush(file_) != 0) { ++failed; }
            std::clearerr(file_); // keep writing; the count stays
            {
                std::lock_guard lock(mutex_);
                io_errors_ += failed;
                writing_ = false;
            }
            written_.notify_all();
            if (stopping) {
                std::uint64_t dropped = 0;
                std::uint64_t io_errors = 0;
                {
                    std::lock_guard lock(mutex_);
                    if (count_ > 0) { continue; }
                    dropped = dropped_;
                    io_errors = io_errors_;
                }
                std::fprintf(file_, "{\"event\":\"pacing_log_end\",\"dropped\":%llu,\"io_errors\":%llu}\n",
                             static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(io_errors));
                std::fflush(file_);
                return;
            }
        }
    }

    std::FILE* file_;
    Format format_;
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable written_;
    std::vector<Record> ring_;
    std::vector<Record> batch_;
    std::size_t head_{};
    std::size_t count_{};
    std::uint64_t dropped_{};
    std::uint64_t io_errors_{};
    bool stop_{false};
    bool writing_{false};
    std::thread writer_;
};

} // namespace aa::diagnostics
