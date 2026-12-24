// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/config/ContentMargins.hpp>
#include <aa/ipc/Control.hpp>
#include <aa/protocol/Messages.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace aa::ipc {

using VideoOption = std::map<std::string, std::string>;

inline constexpr std::string_view kAutomaticVideo = "automatic";
inline constexpr std::string_view kSoftwareVideo = "software";
inline constexpr std::string_view kCopyVideo = "nvdec_cpu";
inline constexpr std::string_view kZeroCopyVideo = "gpu_zero_copy";

// Owned by the managed receiver's control loop. The two choices have independent
// boundaries: display setup at StartProjection and offers at each phone session.
class VideoSettings final {
public:
    VideoSettings(std::filesystem::path file, std::vector<protocol::VideoProfile> profiles,
                  bool operator_profiles);

    [[nodiscard]] core::Result<void> load();
    [[nodiscard]] core::Result<void> set_path(std::string_view path);
    [[nodiscard]] core::Result<void> set_profile(std::string_view profile);
    [[nodiscard]] VideoOption status(std::optional<Viewport> viewport, bool projecting) const;
    [[nodiscard]] std::vector<VideoOption> options(std::optional<Viewport> viewport) const;
    [[nodiscard]] core::Result<void> report_path(std::uint64_t projection, std::string_view effective,
                                                std::string_view cause, bool operator_override);
    // What the registered display can run, before any stream exists (#186).
    // An empty cause makes `automatic` plan gpu_zero_copy from the next
    // projection or path switch on. Without a report it plans software.
    [[nodiscard]] core::Result<void> report_support(std::string_view path, std::string_view cause);
    void end_registration() { support_cause_.reset(); }
    // The route a path choice resolves to: itself, or for `automatic` the
    // zero-copy path when it is usable and software otherwise.
    [[nodiscard]] std::string_view route(std::string_view path) const;
    // The route of the running projection. Changes only with a path switch or
    // when a failed zero-copy path makes `automatic` fall back to software.
    [[nodiscard]] const std::string& planned_route() const noexcept { return route_; }
    [[nodiscard]] bool path_overridden() const noexcept { return path_override_; }
    // `automatic` fell back in this projection.
    [[nodiscard]] bool fell_back() const noexcept { return fell_back_; }
    // It did, and software has not opened yet.
    [[nodiscard]] bool fallback_waiting() const {
        return fell_back_ && effective_path_.empty() && path_cause_.empty();
    }
    // The running phone session's automatic offer differs from the one the
    // planned route calls for: only a new phone session can change it.
    [[nodiscard]] bool automatic_offer_stale() const;
    void begin_projection();
    void end_projection();
    // Whether a phone session may start with the saved profile (#347). A saved
    // explicit profile that the receiver's flags no longer configure is
    // refused, never replaced: only `automatic` falls back. The first refusal
    // in a projection returns newly_refused so the caller logs and signals
    // once. The refusal shows as profile_unavailable until the profile is
    // offerable again or projection ends.
    enum class PhoneGate { open, refused, newly_refused };
    [[nodiscard]] PhoneGate gate_phone();
    [[nodiscard]] bool profile_offerable() const;
    [[nodiscard]] const std::string& requested_profile() const noexcept { return profile_; }
    [[nodiscard]] std::vector<protocol::VideoProfile> begin_phone(std::optional<Viewport> viewport);
    // Every stream list begin_phone() can return under any viewport and any
    // profile setting, for the receiver's ContentMargins (#335).
    [[nodiscard]] std::vector<config::ContentMargins::Offer> margin_offers() const;
    void observe_phone(protocol::VideoProfile profile);
    void reset_phone_selection();
    void phone_selection_timeout();
    void retire_phone();
    void end_phone();

    // Apply now (#221, 1.10.0). The path the display plans for this projection
    // follows the saved one (projecting only). Clears the reported result so
    // the display reports the new route. Also a retry of the same path after
    // a reported failure. keep_effective: the running route already is the
    // new path's route (automatic and software), so nothing reopens.
    void switch_path_now(bool keep_effective = false);
    // Counts switch_path_now() calls: one per live path attempt.
    [[nodiscard]] std::uint64_t path_attempt() const noexcept { return path_attempt_; }
    [[nodiscard]] const std::string& projection_path() const noexcept { return projection_path_; }
    [[nodiscard]] const std::string& effective_path() const noexcept { return effective_path_; }
    [[nodiscard]] const std::string& path_cause() const noexcept { return path_cause_; }
    [[nodiscard]] const std::string& requested_path() const noexcept { return path_; }
    // The profile choice the running phone session was offered with.
    [[nodiscard]] const std::string& session_profile() const noexcept { return phone_profile_; }
    // A phone session is prepared with a non-empty offer.
    [[nodiscard]] bool phone_active() const noexcept { return phone_started_ && !offered_.empty(); }
    [[nodiscard]] const std::optional<protocol::VideoProfile>& selected_profile() const noexcept { return selected_; }
    // Counts begin_phone() calls: a controlled restart is complete once a
    // later session has selected a stream.
    [[nodiscard]] std::uint64_t phone_generation() const noexcept { return phone_generation_; }

private:
    [[nodiscard]] core::Result<void> save(std::string_view path, std::string_view profile);
    [[nodiscard]] std::vector<protocol::VideoProfile> ranked_profiles(std::optional<Viewport> viewport,
                                                                      bool zero_copy) const;
    // Whether an automatic offer made now starts with kZeroCopyVideoProfile.
    [[nodiscard]] bool zero_copy_offer() const;
    void plan_route();

    std::filesystem::path file_;
    std::vector<protocol::VideoProfile> profiles_;
    bool operator_profiles_;
    std::string path_{kAutomaticVideo};
    std::string profile_{kAutomaticVideo};
    std::string phone_profile_;
    std::string projection_path_;
    std::string route_;
    // Unset: no report from the registered display. Empty: usable.
    std::optional<std::string> support_cause_;
    // Why zero copy failed under `automatic`. Outlives the registration, so a
    // display that restarts cannot loop on it; saving a path clears it.
    std::string automatic_failure_;
    bool fell_back_{};
    std::uint64_t projection_{};
    std::string effective_path_;
    std::string path_cause_;
    bool path_override_{};
    std::vector<protocol::VideoProfile> offered_;
    std::optional<Viewport> offer_viewport_;
    std::optional<protocol::VideoProfile> selected_;
    bool selection_timeout_{};
    bool phone_started_{};
    bool profile_refused_{};
    std::uint64_t phone_generation_{};
    std::uint64_t path_attempt_{};
};

} // namespace aa::ipc
