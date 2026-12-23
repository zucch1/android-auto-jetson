// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/Decode.hpp>
#include <aa/consumer/gpu/ZeroCopyPicture.hpp>

#include <cstdint>
#include <map>
#include <string>

namespace aa::display {

// Decoder output can reorder, coalesce or omit submissions. Bound the
// deadline table like the decoder's correlation table and fail closed
// on eviction. A withheld picture never transfers its lease to a presenter.
class PresentationDeadlines final {
public:
    void clear() { budgets_.clear(); }
    void submit(std::uint64_t frame, std::uint32_t budget) {
        budgets_.emplace(frame, budget);
        if (budgets_.size() > 512) { budgets_.erase(budgets_.begin()); }
    }

    template<class Emit>
    bool present(const consumer::DecodedFrame& frame, std::uint64_t now, Emit emit) {
        const auto entry = budgets_.extract(frame.frame);
        if (!entry.empty() && (!entry.mapped() || now <= frame.timestamp_ns ||
                               now - frame.timestamp_ns <= entry.mapped())) {
            return true;
        }
        std::string line = frame.gpu ? R"({"event":"video_zero_copy_disposition")"
                                     : R"({"event":"video_withheld")";
        line += ",\"frame\":" + std::to_string(frame.frame)
              + ",\"sequence\":" + std::to_string(frame.sequence);
        if (frame.gpu) {
            const auto& picture = *frame.gpu;
            line += ",\"stream_id\":" + std::to_string(picture.stream_id)
                  + ",\"capture_generation\":" + std::to_string(picture.capture_generation)
                  + ",\"scheduled_ns\":" + std::to_string(frame.timestamp_ns)
                  + ",\"submitted_ns\":" + std::to_string(picture.submitted_ns)
                  + ",\"decoded_ns\":" + std::to_string(picture.decoded_ns);
        }
        line += R"(,"disposition":"withheld","cause":)";
        line += entry.empty() ? R"("missing_deadline")" : R"("presentation_deadline")";
        emit(line + ",\"frames_withheld\":" + std::to_string(++withheld_) + "}");
        return false;
    }

private:
    std::map<std::uint64_t, std::uint32_t> budgets_{};
    std::uint64_t withheld_{};
};

} // namespace aa::display
