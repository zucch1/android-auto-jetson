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

private:
    [[nodiscard]] core::Result<void> save(std::string_view path, std::string_view profile);
    [[nodiscard]] std::vector<protocol::VideoProfile> ranked_profiles(std::optional<Viewport> viewport) const;

    std::filesystem::path file_;
    std::vector<protocol::VideoProfile> profiles_;
    bool operator_profiles_;
    std::string path_{kAutomaticVideo};
    std::string profile_{kAutomaticVideo};
    std::string phone_profile_;
    std::string projection_path_;
    std::uint64_t projection_{};
    std::string effective_path_;
    std::string path_cause_;
    bool path_override_{};
    std::vector<protocol::VideoProfile> offered_;
    std::optional<protocol::VideoProfile> selected_;
    bool selection_timeout_{};
    bool phone_started_{};
    bool profile_refused_{};
};

} // namespace aa::ipc
