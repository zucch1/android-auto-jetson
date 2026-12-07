// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Result.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace aa::display {

class VideoPathReportQueue final {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kRetryInterval = std::chrono::milliseconds{500};

    // Returns true on a new result, including a refusal with an empty path.
    [[nodiscard]] bool update(std::uint64_t projection, std::string_view path, std::string_view cause) {
        if (projection == 0) return false;
        if (latest_ && latest_->projection != projection) reset();
        if (latest_ && latest_->path == path && latest_->cause == cause) return false;
        latest_ = Report{projection, std::string{path}, std::string{cause}};
        if (!next_attempt_) next_attempt_ = Clock::time_point::min();
        return true;
    }

    // Drive this from the display pump, even when no frames are decoded.
    [[nodiscard]] core::Result<void> flush(std::uint64_t projection, const auto& now, const auto& send) {
        if (!latest_) return {};
        if (latest_->projection != projection) {
            reset();
            return {};
        }
        if (!next_attempt_ || now() < *next_attempt_) return {};

        const auto sent = send(latest_->projection, latest_->path, latest_->cause);
        if (sent) {
            next_attempt_.reset();
        } else if (sent.error().code() == ErrorCode::timeout ||
                   sent.error().code() == ErrorCode::transport_io ||
                   sent.error().code() == ErrorCode::transport_unavailable) {
            next_attempt_ = now() + kRetryInterval;
        } else {
            // The receiver rejects a report whose projection already ended.
            reset();
        }
        return sent;
    }

    void reset() noexcept {
        latest_.reset();
        next_attempt_.reset();
    }

private:
    struct Report {
        std::uint64_t projection;
        std::string path;
        std::string cause;
    };
    std::optional<Report> latest_;
    std::optional<Clock::time_point> next_attempt_;
};

} // namespace aa::display
