// SPDX-License-Identifier: GPL-3.0-or-later
// #221 apply now (contract 1.10.0): takes_effect classes, ApplySettingsNow for
// each class, restart batching and coalescing, the live nvdec_cpu switch after
// zero copy (#354), and the consumer-only control surface.
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/ipc/RuntimeSettings.hpp>
#include <aa/ipc/VideoSettings.hpp>

#include "fakes.hpp"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

namespace {

using aa::ErrorCode;
using aa::config::ScreenExtent;
using aa::config::ScreenInsets;
using aa::ipc::DisplaySettings;
using aa::ipc::LiveApply;
using aa::ipc::VideoSettings;
using Reply = LiveApply::Reply;
using namespace std::chrono_literals;

constexpr std::uint32_t kSessionUid = 1000;

struct TempDir final {
    std::filesystem::path path;
    TempDir() {
        auto pattern = (std::filesystem::temp_directory_path() / "aa-live-apply-XXXXXX").string();
        if (::mkdtemp(pattern.data()) != nullptr) path = pattern;
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

std::vector<aa::protocol::VideoProfile> profiles() {
    return aa::config::parse_video_profiles("1280x720@30:h264,800x480@30:h264").value();
}

// The packaged supervisor's pieces, with a fake transport behind the ports.
struct Rig final {
    explicit Rig(bool operator_profiles = true)
        : video{dir.path / "video-settings", profiles(), operator_profiles} {}
    TempDir dir;
    VideoSettings video;
    aa::config::ContentMargins margins{{}, video.margin_offers()};
    DisplaySettings display{dir.path / "display-description", {}, false, margins};
    std::vector<aa::config::LiveInsetsRequest> sent{};
    bool send_ok{true};
    int restarts{};
    bool restart_ok{true};
    std::vector<std::string> finished{};
    aa::ipc::RuntimeSettings runtime{{}};
    LiveApply apply{video, display, margins,
                    {[this](const aa::config::LiveInsetsRequest& request) -> aa::core::Result<void> {
                         sent.push_back(request);
                         if (!send_ok) return aa::Error{ErrorCode::transport_closed};
                         return {};
                     },
                     [this] {
                         ++restarts;
                         return restart_ok;
                     },
                     [this](std::string_view outcome) { finished.emplace_back(outcome); },
                     [this] { return runtime.restart_pending(); },
                     [this] { return runtime.session_generation(); }}};
    LiveApply::Clock::time_point now{LiveApply::Clock::now()};

    // StartProjection, then one phone session that selects `selected`.
    void project(ScreenExtent selected = {1280, 720}) {
        video.begin_projection();
        session(selected);
    }
    void session(ScreenExtent selected = {1280, 720}) {
        const auto offer = video.begin_phone(std::nullopt);
        display.begin_phone(std::nullopt);
        ASSERT_TRUE(margins.begin(aa::config::offer_extents(offer)));
        launch = margins.advertised()->screen;
        for (const auto& profile : offer) {
            if (profile.width == selected.width && profile.height == selected.height) {
                video.observe_phone(profile);
                margins.select(selected);
            }
        }
    }
    // The supervisor ends the session for a restart.
    void end_session() {
        margins.end();
        video.end_phone();
    }
    [[nodiscard]] Reply call() { return apply.apply(std::nullopt, true, now); }
    // The session's launch screen.
    aa::config::Screen launch{};
    // A replaced link sent its discovery with the launch screen (0) or with
    // the discovery insets of request `id`, as the worker reports it.
    void advertise(std::uint32_t id, LiveApply::Clock::time_point at) {
        if (id == 0) {
            apply.link_advertised(launch.content_insets, launch.stable_content_insets, at);
            return;
        }
        for (const auto& request : sent) {
            if (request.id == id) {
                apply.link_advertised(request.discovery_content, request.discovery_stable, at);
                return;
            }
        }
        ADD_FAILURE() << "no request " << id;
    }
    // The session's answer to the last insets request, then the turn's tick
    // (answers only record; the tick settles).
    void answer(bool applied) {
        apply.insets_result(sent.back().id, applied, now);
        apply.tick(std::nullopt, now);
    }
    void insets(std::uint32_t left) {
        ASSERT_TRUE(display.set({{"content_insets.top", "0"}, {"content_insets.bottom", "0"},
                                 {"content_insets.left", std::to_string(left)}, {"content_insets.right", "0"},
                                 {"width", "1280"}, {"height", "720"}}, std::nullopt));
    }
    [[nodiscard]] std::string status(const std::string& key) const {
        const auto all = apply.status();
        const auto found = all.find(key);
        return found == all.end() ? std::string{} : found->second;
    }
};

TEST(LiveApply, ReportsApplyClassForEveryOptionAndField) {
    using aa::ipc::ApplyClass;
    EXPECT_EQ(aa::ipc::display_field_apply_class("content_insets.left"), ApplyClass::live);
    EXPECT_EQ(aa::ipc::display_field_apply_class("stable_content_insets"), ApplyClass::live);
    for (const auto* field : {"density", "real_density", "pixel_aspect_ratio_e4", "width_margin", "height_margin"}) {
        EXPECT_EQ(aa::ipc::display_field_apply_class(field), ApplyClass::reconnect) << field;
    }
    Rig rig;
    for (const auto& option : rig.video.options(std::nullopt)) {
        EXPECT_EQ(option.at("takes_effect"), "next_session");  // 1.8.0 clients see no change
        EXPECT_EQ(option.at("apply_class"), option.at("kind") == "path" ? "live_gap" : "reconnect");
    }
    const auto settings = rig.video.status(std::nullopt, false);
    EXPECT_EQ(settings.at("apply_class.path"), "live_gap");
    EXPECT_EQ(settings.at("apply_class.profile"), "reconnect");
    const auto description = rig.display.status(std::nullopt);
    EXPECT_EQ(description.at("takes_effect"), "next_session");
    EXPECT_EQ(description.at("apply_class"), "reconnect");
    EXPECT_EQ(description.at("apply_class.content_insets"), "live");
    EXPECT_EQ(description.at("apply_class.density"), "reconnect");
}

TEST(LiveApply, WithoutARunningProjectionEverythingWaitsForTheNextStart) {
    Rig rig;
    ASSERT_TRUE(rig.display.set({{"density", "240"}}, std::nullopt));
    EXPECT_EQ(rig.apply.apply(std::nullopt, false, rig.now), Reply::next_session);
    // Projecting, but no phone session yet: the next session reads them.
    rig.video.begin_projection();
    EXPECT_EQ(rig.call(), Reply::next_session);
    EXPECT_EQ(rig.restarts, 0);
    EXPECT_TRUE(rig.sent.empty());
    EXPECT_EQ(rig.status("outcome"), "idle");
    EXPECT_TRUE(rig.finished.empty());
}

TEST(LiveApply, NothingChangedIsNothingToApply) {
    Rig rig;
    rig.project();
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.restarts, 0);
    EXPECT_TRUE(rig.sent.empty());
}

TEST(LiveApply, InsetsGoOutLiveScaledToTheSelectedStreamAndTheEchoConfirmsThem) {
    Rig rig;
    rig.project({800, 480});
    ASSERT_TRUE(rig.display.set({{"content_insets.top", "0"}, {"content_insets.bottom", "0"},
                                 {"content_insets.left", "200"}, {"content_insets.right", "0"},
                                 {"width", "1280"}, {"height", "720"}}, std::nullopt));
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 1U);
    EXPECT_EQ(rig.sent[0].content, (ScreenInsets{0, 0, 125, 0}));  // 200 * 800 / 1280
    EXPECT_EQ(rig.sent[0].stable, ScreenInsets{});
    EXPECT_EQ(rig.sent[0].stream, (ScreenExtent{800, 480}));  // checked for this stream
    // #361: a later link advertises them in the primary's pixels.
    EXPECT_EQ(rig.sent[0].discovery_content, (ScreenInsets{0, 0, 200, 0}));
    EXPECT_EQ(rig.sent[0].discovery_stable, ScreenInsets{});
    EXPECT_EQ(rig.restarts, 0);
    EXPECT_EQ(rig.status("insets"), "pending");
    EXPECT_EQ(rig.status("outcome"), "applying");
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("outcome"), "applied");
    ASSERT_EQ(rig.finished, std::vector<std::string>{"applied"});
    // The confirmed insets are now the running ones.
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.sent.size(), 1U);
}

TEST(LiveApply, UnacknowledgedOrUnsendableInsetsFail) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.display.set({{"stable_content_insets.top", "40"}, {"stable_content_insets.bottom", "0"},
                                 {"stable_content_insets.left", "0"}, {"stable_content_insets.right", "0"},
                                 {"width", "1280"}, {"height", "720"}}, std::nullopt));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kInsetsTimeout);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "insets_not_acknowledged");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
    // A late echo changes nothing.
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "failed");

    rig.send_ok = false;
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "insets_send_failed");
    EXPECT_EQ(rig.finished, (std::vector<std::string>{"failed", "failed"}));
}

TEST(LiveApply, PathSwitchesInTheProjectionAndCompletesWhenTheDisplayReportsIt) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kZeroCopyVideo));
    EXPECT_EQ(rig.video.projection_path(), "automatic");
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.video.projection_path(), "gpu_zero_copy");
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("planned.path"), "gpu_zero_copy");
    EXPECT_TRUE(rig.apply.path_switch_waiting());
    EXPECT_EQ(rig.status("path"), "switching");
    EXPECT_EQ(rig.restarts, 0);
    // The old route no longer matches the plan.
    EXPECT_EQ(rig.video.report_path(1, "software", "", false).error().code(), ErrorCode::invalid_argument);
    ASSERT_TRUE(rig.video.report_path(1, "gpu_zero_copy", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_FALSE(rig.apply.path_switch_waiting());
    EXPECT_EQ(rig.status("path"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

// #186: `automatic` pairs the zero-copy path with a 1080p60-first offer.
using Offer = std::vector<aa::protocol::VideoProfile>;
constexpr aa::protocol::VideoProfile k1080p60{1920, 1080, 60};
constexpr aa::protocol::VideoProfile k720p30{1280, 720, 30};
constexpr aa::protocol::VideoProfile k480p30{800, 480, 30};

TEST(AutomaticVideo, OffersThe1080p60ProfileOnlyForAReportedZeroCopyPath) {
    Rig rig{false};
    const auto offer = [&](std::optional<aa::ipc::Viewport> viewport = std::nullopt) {
        rig.video.begin_projection();
        auto profiles = rig.video.begin_phone(viewport);
        rig.video.end_projection();
        return profiles;
    };
    const auto planned = [&] { return rig.video.status(std::nullopt, false).at("planned.path"); };
    // A display that reports nothing keeps the software baseline.
    EXPECT_EQ(offer(), (Offer{k720p30, k480p30}));
    EXPECT_EQ(planned(), "software");
    for (const auto* cause : {"not_built", "runtime_missing", "layout_unqualified", "import_failed"}) {
        ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", cause));
        EXPECT_EQ(offer(), (Offer{k720p30, k480p30})) << cause;
        EXPECT_EQ(planned(), "software");
        EXPECT_EQ(rig.video.status(std::nullopt, false).at("automatic.cause"), cause);
    }
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
    EXPECT_EQ(planned(), "gpu_zero_copy");
    EXPECT_EQ(rig.video.status(std::nullopt, false).at("automatic.cause"), "");
    EXPECT_EQ(rig.video.status(std::nullopt, false).at("preferred.profile"), "1920x1080@60:h264");
    EXPECT_EQ(offer(), (Offer{k1080p60, k720p30, k480p30}));
    EXPECT_EQ(offer(aa::ipc::Viewport{1920, 1080, 160}), (Offer{k1080p60, k720p30, k480p30}));
    // The viewport rule is unchanged: a smaller pane is not sent 1080p.
    EXPECT_EQ(offer(aa::ipc::Viewport{1280, 720, 160}), (Offer{k720p30, k480p30}));
    EXPECT_EQ(offer(aa::ipc::Viewport{640, 400, 160}), (Offer{k480p30}));

    // Explicit choices keep their offers.
    ASSERT_TRUE(rig.video.set_profile("1280x720@30:h264"));
    EXPECT_EQ(offer(), (Offer{k720p30}));
    ASSERT_TRUE(rig.video.set_profile("automatic"));
    for (const auto path : {aa::ipc::kSoftwareVideo, aa::ipc::kCopyVideo, aa::ipc::kZeroCopyVideo}) {
        ASSERT_TRUE(rig.video.set_path(path));
        EXPECT_EQ(planned(), path);
        EXPECT_EQ(offer(), (Offer{k720p30, k480p30})) << path;
    }
    ASSERT_TRUE(rig.video.set_path("automatic"));
    EXPECT_EQ(offer(), (Offer{k1080p60, k720p30, k480p30}));
    // The report belongs to the registration.
    rig.video.end_registration();
    EXPECT_EQ(offer(), (Offer{k720p30, k480p30}));

    EXPECT_FALSE(rig.video.report_support("software", ""));
    EXPECT_FALSE(rig.video.report_support("gpu_zero_copy", "untrusted text"));

    // --video-profiles still sets the list and its order.
    Rig listed{true};
    ASSERT_TRUE(listed.video.report_support("gpu_zero_copy", ""));
    listed.video.begin_projection();
    EXPECT_EQ(listed.video.begin_phone(std::nullopt), (Offer{k720p30, k480p30}));
    EXPECT_FALSE(listed.video.automatic_offer_stale());
}

TEST(AutomaticVideo, AFailedOpenReplacesTheSessionAtTheSoftwareBaseline) {
    Rig rig{false};
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
    rig.project({1920, 1080});
    ASSERT_EQ(rig.video.selected_profile(), k1080p60);
    ASSERT_TRUE(rig.video.report_path(1, "", "import_failed", false));
    auto status = rig.video.status(std::nullopt, true);
    EXPECT_EQ(status.at("planned.path"), "software");
    EXPECT_EQ(status.at("path.cause"), "import_failed");
    EXPECT_TRUE(rig.video.fallback_waiting());

    // The transport may not take the restart at once; it is asked only once
    // per phone session after that.
    rig.restart_ok = false;
    rig.apply.tick(std::nullopt, rig.now);
    rig.restart_ok = true;
    rig.apply.tick(std::nullopt, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 2);
    rig.end_session();
    rig.session({1280, 720});
    EXPECT_EQ(rig.video.selected_profile(), k720p30);
    EXPECT_FALSE(rig.video.automatic_offer_stale());
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 2);
    EXPECT_FALSE(rig.video.fallback_waiting());
    status = rig.video.status(std::nullopt, true);
    EXPECT_EQ(status.at("effective.path"), "software");
    EXPECT_EQ(status.at("path.cause"), "import_failed");
    EXPECT_TRUE(rig.finished.empty());

    // A display that restarts and reports support again does not loop on it.
    rig.video.end_projection();
    rig.video.end_registration();
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
    rig.project({1280, 720});
    EXPECT_EQ(rig.video.planned_route(), "software");
    ASSERT_TRUE(rig.video.report_path(2, "software", "", false));

    // Choosing automatic again tries zero copy once more, live.
    ASSERT_TRUE(rig.video.set_path("automatic"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.video.planned_route(), "gpu_zero_copy");
    EXPECT_EQ(rig.status("path"), "switching");
    EXPECT_EQ(rig.status("restart"), "restarting");
}

TEST(AutomaticVideo, AFallbackWithinTheBaselineNeedsNoNewSession) {
    Rig rig{false};
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
    ASSERT_TRUE(rig.video.set_profile("1280x720@30:h264"));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 0);
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));
    // Software failing too is a plain failure.
    ASSERT_TRUE(rig.video.report_path(1, "", "runtime_missing", false));
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"), "runtime_missing");
    EXPECT_FALSE(rig.video.fallback_waiting());
}

TEST(AutomaticVideo, LiveSwitchesMoveThePathAndTheOfferTogether) {
    Rig rig{false};
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
    rig.project({1920, 1080});
    ASSERT_TRUE(rig.video.report_path(1, "gpu_zero_copy", "", false));
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);

    // To software: it must not be left on the 1080p60 stream.
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kSoftwareVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    rig.end_session();
    rig.session({1280, 720});
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");

    // And back: 1080p60 again.
    ASSERT_TRUE(rig.video.set_path("automatic"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 2);
    rig.end_session();
    rig.session({1920, 1080});
    EXPECT_EQ(rig.video.selected_profile(), k1080p60);

    // This time zero copy fails: the batch waits for software and applies.
    ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 3);
    EXPECT_EQ(rig.status("path"), "switching");
    rig.end_session();
    rig.session({1280, 720});
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");

    // An explicit zero-copy path runs the same decoder with the baseline.
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kZeroCopyVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 3);
}

TEST(LiveApply, PathFailureIsReportedWithTheDisplaysCauseNeverAFallback) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "failed");
    EXPECT_EQ(rig.status("reason"), "decode_failed");
    EXPECT_EQ(rig.video.requested_path(), "nvdec_cpu");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});

    // No report at all times out.
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kSoftwareVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kPathTimeout);
    EXPECT_EQ(rig.status("reason"), "path_not_reported");
}

TEST(LiveApply, NvdecAfterZeroCopySwitchesLive354) {
    // #354 is fixed in the display (the zero-copy decoder freed NVIDIA's
    // buffers wrongly): the switch runs live like any other.
    Rig rig;
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kZeroCopyVideo));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "gpu_zero_copy", "", false));
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.video.projection_path(), "nvdec_cpu");
    EXPECT_TRUE(rig.apply.path_switch_waiting());
    EXPECT_EQ(rig.status("path"), "switching");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_FALSE(rig.apply.path_switch_waiting());
    EXPECT_EQ(rig.status("path"), "applied");
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.status("reason"), "");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, ReconnectChangesShareOneRestart) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.display.set({{"density", "240"}, {"content_insets.top", "10"}, {"content_insets.bottom", "0"},
                                 {"content_insets.left", "0"}, {"content_insets.right", "0"},
                                 {"width", "1280"}, {"height", "720"}}, std::nullopt));
    ASSERT_TRUE(rig.video.set_profile("800x480@30:h264"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    EXPECT_TRUE(rig.sent.empty());  // the new session advertises the insets
    EXPECT_EQ(rig.status("restart"), "restarting");
    // More calls before the new session starts are absorbed by it.
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    EXPECT_EQ(rig.status("restart.follow_up"), "");

    rig.end_session();
    rig.session({800, 480});
    EXPECT_EQ(rig.margins.advertised()->screen.density, 240U);
    rig.apply.tick(std::nullopt, rig.now + 4s);
    EXPECT_EQ(rig.status("restart"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.restarts, 1);
}

TEST(LiveApply, NonLiveRuntimeSettingsJoinTheControlledRestart) {
    // Runtime settings (#221, 1.11.0): a changed next_session setting of the
    // running transport restarts the session; a live one never does.
    Rig rig;
    rig.project();
    rig.runtime.begin_session(aa::ipc::RuntimeSettings::Transport::wired);
    ASSERT_TRUE(rig.runtime.set("wired.idr_recovery", "transition"));
    ASSERT_TRUE(rig.runtime.set("wireless.video_pacing", "off"));
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.restarts, 0);
    ASSERT_TRUE(rig.runtime.set("wired.video_pacing", "on"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    EXPECT_EQ(rig.status("restart"), "restarting");
    rig.end_session();
    rig.runtime.end_session();
    rig.session();
    rig.runtime.begin_session(aa::ipc::RuntimeSettings::Transport::wired);
    rig.apply.tick(std::nullopt, rig.now + 4s);
    EXPECT_EQ(rig.status("restart"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.restarts, 1);
}

TEST(LiveApply, PendingRuntimeSettingRestartsARunWithoutAPhone) {
    // Review of #364: the wireless run reads its media settings when it
    // starts, before any phone connects. A change while it waits for a phone
    // (or between reconnects) restarts the run instead of deferring to a
    // phone that would get the stale values.
    using Transport = aa::ipc::RuntimeSettings::Transport;
    Rig rig;
    rig.video.begin_projection();
    rig.runtime.begin_session(Transport::wireless);
    EXPECT_EQ(rig.call(), Reply::next_session);  // nothing pending yet
    EXPECT_EQ(rig.restarts, 0);
    ASSERT_TRUE(rig.runtime.set("wireless.video_pacing", "off"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    EXPECT_EQ(rig.status("restart"), "restarting");
    // The run ends; until the new one reads its settings the restart waits.
    rig.runtime.end_session();
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_EQ(rig.status("restart"), "restarting");
    rig.runtime.begin_session(Transport::wireless);
    rig.apply.tick(std::nullopt, rig.now + 2s);
    EXPECT_EQ(rig.status("restart"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_FALSE(rig.runtime.restart_pending());
    EXPECT_EQ(rig.call(), Reply::next_session);
    EXPECT_EQ(rig.restarts, 1);
}

TEST(LiveApply, RuntimeChangeAfterTheReplacementRunReadItsValuesRestartsAgain) {
    // Review of #364 round 2: a phone is connected; the first apply restarts
    // for video_max_unacked=2. The replacement run reads 2 before any phone
    // reconnects; a second apply then saves 3. The batch must not settle
    // applied on the phone's next session while the run still uses 2.
    using Transport = aa::ipc::RuntimeSettings::Transport;
    Rig rig;
    rig.project();
    rig.runtime.begin_session(Transport::wireless);
    ASSERT_TRUE(rig.runtime.set("wireless.video_max_unacked", "2"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    // The controlled restart: the old run and phone session end, the
    // replacement run reads its values, no phone yet.
    rig.end_session();
    rig.runtime.end_session();
    rig.runtime.begin_session(Transport::wireless);
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_EQ(rig.status("restart"), "restarting");
    EXPECT_EQ(rig.restarts, 1);
    // The second apply, between the replacement run's snapshot and its
    // first phone offer: a fresh restart, at once.
    ASSERT_TRUE(rig.runtime.set("wireless.video_max_unacked", "3"));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_EQ(rig.restarts, 2);
    EXPECT_EQ(rig.status("restart"), "restarting");
    EXPECT_TRUE(rig.finished.empty());
    // Had that run got a phone, its session would still not settle the batch.
    rig.runtime.end_session();
    rig.runtime.begin_session(Transport::wireless);  // reads 3
    rig.apply.tick(std::nullopt, rig.now + 2s);
    EXPECT_EQ(rig.status("restart"), "restarting");  // the first restart waited for a phone
    rig.session();
    rig.apply.tick(std::nullopt, rig.now + 3s);
    EXPECT_EQ(rig.status("restart"), "applied");
    EXPECT_FALSE(rig.runtime.restart_pending());
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_EQ(rig.restarts, 2);
}

TEST(LiveApply, ARestartIsNeverAppliedWhileARuntimeSettingIsStillPending) {
    // The general rule: the replacement session read stale runtime values
    // (no second apply was called): a fresh restart, not applied.
    using Transport = aa::ipc::RuntimeSettings::Transport;
    Rig rig;
    rig.project();
    rig.runtime.begin_session(Transport::wired);
    ASSERT_TRUE(rig.runtime.set("wired.video_pacing", "on"));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.end_session();
    rig.runtime.end_session();
    rig.runtime.begin_session(Transport::wired);  // reads "on"
    ASSERT_TRUE(rig.runtime.set("wired.video_pacing", "off"));
    rig.session();
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_EQ(rig.restarts, 2);
    EXPECT_EQ(rig.status("restart"), "restarting");
    rig.end_session();
    rig.runtime.end_session();
    rig.runtime.begin_session(Transport::wired);
    rig.session();
    rig.apply.tick(std::nullopt, rig.now + 2s);
    EXPECT_EQ(rig.status("restart"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, RuntimeValuesThatKeepChangingEndTheBatchAfterBoundedRestarts) {
    // Review of #364 round 3: a value changed after every replacement run's
    // snapshot must not restart forever. Follow-ups keep the batch deadline
    // and stop after kMaxRestartFollowUps, ending the batch failed.
    using Transport = aa::ipc::RuntimeSettings::Transport;
    Rig rig;
    rig.project();
    rig.runtime.begin_session(Transport::wireless);
    ASSERT_TRUE(rig.runtime.set("wireless.video_max_unacked", "2"));
    EXPECT_EQ(rig.call(), Reply::applying);
    for (int turn = 0; turn < 50 && rig.status("restart") == "restarting"; ++turn) {
        rig.runtime.end_session();
        rig.runtime.begin_session(Transport::wireless);
        ASSERT_TRUE(rig.runtime.set("wireless.video_max_unacked", turn % 2 == 0 ? "3" : "2"));
        rig.apply.tick(std::nullopt, rig.now + std::chrono::milliseconds{100 * (turn + 1)});
    }
    EXPECT_EQ(rig.restarts, 1 + static_cast<int>(LiveApply::kMaxRestartFollowUps));
    EXPECT_EQ(rig.status("restart"), "failed");
    EXPECT_EQ(rig.status("reason"), "runtime_settings_pending");
    EXPECT_EQ(rig.status("outcome"), "failed");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
    // A new call starts a fresh batch with a fresh deadline.
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 2 + static_cast<int>(LiveApply::kMaxRestartFollowUps));
    EXPECT_EQ(rig.status("restart"), "restarting");
}

TEST(LiveApply, RuntimeFollowUpRestartsKeepTheBatchDeadline) {
    using Transport = aa::ipc::RuntimeSettings::Transport;
    Rig rig;
    rig.project();
    rig.runtime.begin_session(Transport::wireless);
    ASSERT_TRUE(rig.runtime.set("wireless.video_pacing", "off"));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.runtime.end_session();
    rig.runtime.begin_session(Transport::wireless);
    ASSERT_TRUE(rig.runtime.set("wireless.video_pacing", "on"));
    rig.apply.tick(std::nullopt, rig.now + 20s);
    EXPECT_EQ(rig.restarts, 2);  // one follow-up, inside the first 30 s
    rig.runtime.end_session();
    rig.runtime.begin_session(Transport::wireless);
    ASSERT_TRUE(rig.runtime.set("wireless.video_pacing", "off"));
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kRestartTimeout);
    EXPECT_EQ(rig.restarts, 2);  // past the first restart's deadline: no more
    EXPECT_EQ(rig.status("restart"), "failed");
    EXPECT_EQ(rig.status("reason"), "runtime_settings_pending");
}

TEST(LiveApply, ARequestAfterTheNewSessionStartedGetsOneFollowUpRestart) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.display.set({{"density", "240"}}, std::nullopt));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.end_session();
    rig.session();  // new session started, no selection seen by tick yet
    ASSERT_TRUE(rig.display.set({{"density", "320"}}, std::nullopt));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    EXPECT_EQ(rig.status("restart.follow_up"), "true");
    rig.apply.tick(std::nullopt, rig.now + 4s);
    EXPECT_EQ(rig.restarts, 2);  // exactly one more, for both calls
    EXPECT_EQ(rig.status("restart"), "restarting");
    EXPECT_TRUE(rig.finished.empty());
    rig.end_session();
    rig.session();
    EXPECT_EQ(rig.margins.advertised()->screen.density, 320U);
    rig.apply.tick(std::nullopt, rig.now + 8s);
    EXPECT_EQ(rig.status("restart"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, RestartFailuresAreReported) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_profile("800x480@30:h264"));
    rig.restart_ok = false;
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("restart"), "failed");
    EXPECT_EQ(rig.status("reason"), "restart_unavailable");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});

    rig.restart_ok = true;
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kRestartTimeout);
    EXPECT_EQ(rig.status("restart"), "failed");
    EXPECT_EQ(rig.status("reason"), "restart_timeout");
    EXPECT_EQ(rig.finished, (std::vector<std::string>{"failed", "failed"}));
}

TEST(LiveApply, StoppingProjectionCancelsWhatIsInFlight) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_profile("800x480@30:h264"));
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kSoftwareVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.end_projection();
    EXPECT_EQ(rig.status("restart"), "cancelled");
    EXPECT_EQ(rig.status("path"), "cancelled");
    EXPECT_FALSE(rig.apply.path_switch_waiting());
    // The cut-short batch settles as cancelled, once, never as a previous
    // batch's outcome (review of #356 P2-3).
    EXPECT_EQ(rig.status("outcome"), "cancelled");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"cancelled"});
    rig.apply.end_projection();
    EXPECT_EQ(rig.finished, std::vector<std::string>{"cancelled"});
    // A new consumer starts with no outcome.
    rig.apply.forget();
    EXPECT_EQ(rig.status("outcome"), "idle");
    EXPECT_EQ(rig.status("restart"), "");
}

TEST(LiveApply, AStaleEchoNeverCompletesANewerApplyAndARevertStillGoesOut) {
    // Review of #356 P1-1: one request in flight; its answer settles only it.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 1U);
    const auto first = rig.sent.back().id;
    // The user reverts to the original insets before the phone answered.
    ASSERT_TRUE(rig.display.set({}, std::nullopt));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.sent.size(), 1U);  // waits for the one in flight
    // A foreign or repeated id is ignored.
    rig.apply.insets_result(first + 100, true, rig.now);
    EXPECT_EQ(rig.status("insets"), "pending");
    // The first answer settles the first request only, then the revert goes out.
    rig.apply.insets_result(first, true, rig.now);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_NE(rig.sent.back().id, first);
    EXPECT_EQ(rig.sent.back().content, ScreenInsets{});
    EXPECT_EQ(rig.status("insets"), "pending");
    EXPECT_EQ(rig.status("outcome"), "applying");
    EXPECT_TRUE(rig.finished.empty());
    rig.apply.insets_result(first, true, rig.now);  // stale again
    EXPECT_EQ(rig.status("insets"), "pending");
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
}

TEST(LiveApply, ALinkResetForgetsConfirmedInsetsAndFailsTheOneInFlight) {
    // Review of #356 P2-1: a wired worker's in-session USB reconnect.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);  // the new link advertised the launch screen
    EXPECT_EQ(rig.call(), Reply::applying);  // the new link lost them
    ASSERT_EQ(rig.sent.size(), 2U);
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    // Confirmations are bound to the stream they were confirmed on.
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    rig.margins.select(ScreenExtent{800, 480});
    rig.video.observe_phone(profiles().back());
    EXPECT_EQ(rig.call(), Reply::applying);
}

TEST(LiveApply, AnEquivalentRouteSettlesAtOnceAndAFailedPathCanBeRetried) {
    // Review of #356 P2-2.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));  // automatic runs software
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kSoftwareVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.video.projection_path(), "software");
    EXPECT_EQ(rig.status("path"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_FALSE(rig.apply.path_switch_waiting());
    // A path that failed in this projection is tried again on the next apply.
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "failed");
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("path"), "switching");
    EXPECT_TRUE(rig.video.path_cause().empty());
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "applied");
}

struct ServiceFixture final {
    aa::ipc::test::FakePeerCredentials credentials{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    aa::ipc::test::RecordingPhoneDirectory phones{};
};

TEST(LiveApply, OnlyTheActiveConsumerOnThePackagedSupervisorMayApply) {
    Rig rig;
    ServiceFixture fixture;
    aa::ipc::ProjectionPolicy policy{};
    policy.ready = true;
    policy.video = &rig.video;
    policy.display = &rig.display;
    policy.apply = &rig.apply;
    aa::ipc::ControlService service{{kSessionUid}, {fixture.credentials, fixture.events, fixture.ids,
                                                    fixture.phones, nullptr, {}, {}, &policy, {}, &rig.margins}};
    aa::ipc::ControlService standalone{{kSessionUid}, {fixture.credentials, fixture.events, fixture.ids,
                                                       fixture.phones, nullptr, {}, {}, nullptr, {}, &rig.margins}};
    EXPECT_EQ(service.capabilities().at("settings.apply_now"), "true");
    EXPECT_FALSE(service.legacy_capabilities().contains("settings.apply_now"));
    EXPECT_LE(service.legacy_capabilities().size(), 16U);
    EXPECT_FALSE(standalone.capabilities().contains("settings.apply_now"));

    const aa::ipc::BusName owner{":1.81"};
    const aa::ipc::BusName same_uid{":1.82"};
    const aa::ipc::BusName wrong_uid{":1.83"};
    const aa::ipc::BusName name{"org.custom.ConsumerA"};
    fixture.credentials.add_connection(owner, kSessionUid);
    fixture.credentials.add_connection(same_uid, kSessionUid);
    fixture.credentials.add_connection(wrong_uid, kSessionUid + 1);
    fixture.credentials.set_owner(name, owner);

    // #357: no registered consumer is ConsumerRejected, another caller while
    // one is registered is PeerUnauthorized.
    EXPECT_EQ(service.apply_settings_now(owner).error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(service.apply_status(owner).error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(service.register_consumer(owner, name));
    for (const auto& outsider : {same_uid, wrong_uid}) {
        EXPECT_EQ(service.apply_settings_now(outsider).error().code(), ErrorCode::ipc_peer_unauthorized);
        EXPECT_EQ(service.apply_status(outsider).error().code(), ErrorCode::ipc_peer_unauthorized);
    }
    EXPECT_EQ(service.apply_settings_now(owner).value(), "next_session");
    EXPECT_EQ(service.apply_status(owner).value().at("outcome"), "idle");

    // A path switch turns the display's next IDR request into a forced keyframe.
    ASSERT_TRUE(service.start_projection(owner));
    rig.session();
    ASSERT_TRUE(service.set_video_choice(owner, true, aa::ipc::kSoftwareVideo));
    EXPECT_EQ(service.apply_settings_now(owner).value(), "applying");
    EXPECT_EQ(service.apply_status(owner).value().at("path"), "switching");
    ASSERT_TRUE(service.request_idr_recovery(owner));
    EXPECT_TRUE(service.consume_forced_keyframe_request());
    EXPECT_FALSE(service.consume_idr_recovery_request());
    // StopProjection cancels it.
    ASSERT_TRUE(service.stop_projection(owner));
    EXPECT_EQ(service.apply_status(owner).value().at("path"), "cancelled");

    ASSERT_TRUE(standalone.register_consumer(owner, name));
    EXPECT_EQ(standalone.apply_settings_now(owner).error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(standalone.apply_status(owner).error().code(), ErrorCode::session_illegal_transition);
}

// A GLX display (infotainment today) runs nvdec_cpu and never reports zero
// copy, or reports that it lacks it. It may take over from one that did.
TEST(AutomaticVideo, ADisplayWithoutZeroCopyIsNeverOffered1080p60) {
    for (const char* cause : {static_cast<const char*>(nullptr), "runtime_missing"}) {
        Rig rig{false};
        ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
        ASSERT_EQ(rig.video.planned_route(), "");
        rig.video.end_registration();
        if (cause) {
            ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", cause));
        }

        rig.video.begin_projection();
        const aa::ipc::Viewport panel{1920, 1080, 160};
        EXPECT_EQ(rig.video.begin_phone(panel), (Offer{k720p30, k480p30}));
        ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", true));
        EXPECT_FALSE(rig.video.automatic_offer_stale());
        EXPECT_EQ(rig.video.status(panel, true).at("effective.path"), "nvdec_cpu");
        EXPECT_EQ(rig.video.status(panel, true).at("preferred.profile"), "1280x720@30:h264");
        // The next phone session of the same projection keeps the baseline.
        EXPECT_EQ(rig.video.begin_phone(panel), (Offer{k720p30, k480p30}));
        rig.video.end_projection();

        // Saved explicitly, without a command-line override, it is the same.
        ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
        rig.video.begin_projection();
        EXPECT_EQ(rig.video.begin_phone(panel), (Offer{k720p30, k480p30}));
        ASSERT_TRUE(rig.video.report_path(2, "nvdec_cpu", "", false));
        EXPECT_FALSE(rig.video.automatic_offer_stale());
    }
}

// #483: nvdec_cpu, chosen explicitly and reported usable, gets the same offer.
TEST(AutomaticVideo, OffersThe1080p60ProfileForAReportedAndChosenCopyPath) {
    Rig rig{false};
    const auto offer = [&](std::optional<aa::ipc::Viewport> viewport = std::nullopt) {
        rig.video.begin_projection();
        auto profiles = rig.video.begin_phone(viewport);
        rig.video.end_projection();
        return profiles;
    };
    const Offer baseline{k720p30, k480p30};
    const Offer wide{k1080p60, k720p30, k480p30};
    const auto preferred = [&] { return rig.video.status(std::nullopt, false).at("preferred.profile"); };

    // The report alone selects nothing: `automatic` is zero copy or software.
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
    EXPECT_EQ(rig.video.status(std::nullopt, false).at("planned.path"), "software");
    EXPECT_EQ(rig.video.status(std::nullopt, false).at("automatic.cause"), "");
    EXPECT_EQ(offer(), baseline);
    for (const auto path : {aa::ipc::kSoftwareVideo, aa::ipc::kZeroCopyVideo}) {
        ASSERT_TRUE(rig.video.set_path(path));
        EXPECT_EQ(offer(), baseline) << path;
    }

    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    EXPECT_EQ(preferred(), "1920x1080@60:h264");
    EXPECT_EQ(offer(), wide);
    EXPECT_EQ(offer(aa::ipc::Viewport{1920, 1080, 160}), wide);
    EXPECT_EQ(offer(aa::ipc::Viewport{1919, 1080, 160}), baseline);
    EXPECT_EQ(offer(aa::ipc::Viewport{640, 400, 160}), (Offer{k480p30}));
    // The two reports are separate.
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", "runtime_missing"));
    EXPECT_EQ(offer(), wide);
    EXPECT_EQ(rig.video.status(std::nullopt, false).at("automatic.cause"), "runtime_missing");
    ASSERT_TRUE(rig.video.set_profile("800x480@30:h264"));
    EXPECT_EQ(offer(), (Offer{k480p30}));
    ASSERT_TRUE(rig.video.set_profile("automatic"));

    // A cause, or a zero-copy report only, keeps the baseline.
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", "hardware_unavailable"));
    EXPECT_EQ(offer(), baseline);
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
    EXPECT_EQ(offer(), baseline);
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
    EXPECT_EQ(offer(), wide);
    rig.video.end_registration();
    EXPECT_EQ(offer(), baseline);
    EXPECT_EQ(preferred(), "1280x720@30:h264");
    EXPECT_FALSE(rig.video.report_support("nvdec_cpu", "untrusted text"));

    // --video-profiles still sets the list and its order.
    Rig listed{true};
    ASSERT_TRUE(listed.video.report_support("nvdec_cpu", ""));
    ASSERT_TRUE(listed.video.set_path("nvdec_cpu"));
    listed.video.begin_projection();
    EXPECT_EQ(listed.video.begin_phone(std::nullopt), baseline);
    EXPECT_FALSE(listed.video.automatic_offer_stale());
}

TEST(AutomaticVideo, AFailedCopyPathRestartsTheSessionOnceAndNeverBecomesSoftware) {
    Rig rig{false};
    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
    rig.project({1920, 1080});
    ASSERT_EQ(rig.video.selected_profile(), k1080p60);
    ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
    EXPECT_EQ(rig.video.planned_route(), "nvdec_cpu");
    EXPECT_FALSE(rig.video.report_path(1, "software", "", false));
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"), "decode_failed");

    // Asked until the transport takes it, then once per phone session.
    rig.restart_ok = false;
    rig.apply.tick(std::nullopt, rig.now);
    rig.restart_ok = true;
    rig.apply.tick(std::nullopt, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 2);
    rig.end_session();
    rig.session({1280, 720});
    EXPECT_EQ(rig.video.selected_profile(), k720p30);

    // The retry on the baseline stream may fail too: no further restart.
    ASSERT_TRUE(rig.video.report_path(1, "", "hardware_unavailable", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 2);
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"), "hardware_unavailable");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 2);
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("effective.path"), "nvdec_cpu");
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"), "decode_failed");
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_TRUE(rig.finished.empty());

    // A display that restarts and reports support again does not loop on it.
    rig.video.end_projection();
    rig.video.end_registration();
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
    rig.project({1280, 720});
    EXPECT_EQ(rig.video.selected_profile(), k720p30);
    ASSERT_TRUE(rig.video.report_path(2, "nvdec_cpu", "", false));
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"), "decode_failed");

    // Choosing it again offers 1080p60 once more, without reopening the path.
    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("restart"), "restarting");
    EXPECT_EQ(rig.video.effective_path(), "nvdec_cpu");
    EXPECT_EQ(rig.restarts, 3);
    rig.end_session();
    rig.session({1920, 1080});
    EXPECT_EQ(rig.video.selected_profile(), k1080p60);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
}

// Review of #484: the batch waits for the retry on the replacement session.
TEST(AutomaticVideo, ALiveSwitchToTheCopyPathIsDecidedByTheRetry) {
    for (const bool retry_works : {true, false}) {
        Rig rig{false};
        ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
        rig.project();
        ASSERT_TRUE(rig.video.report_path(1, "software", "", false));
        ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
        EXPECT_EQ(rig.call(), Reply::applying);
        rig.end_session();
        rig.session({1920, 1080});
        rig.apply.tick(std::nullopt, rig.now);
        ASSERT_EQ(rig.restarts, 1);

        ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
        rig.apply.tick(std::nullopt, rig.now);
        rig.apply.tick(std::nullopt, rig.now);
        EXPECT_EQ(rig.restarts, 2);  // the switch, then one fallback
        EXPECT_EQ(rig.status("path"), "switching");
        EXPECT_TRUE(rig.finished.empty());
        EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"), "decode_failed");
        EXPECT_EQ(rig.video.planned_route(), "nvdec_cpu");
        rig.end_session();
        rig.session({1280, 720});
        rig.apply.tick(std::nullopt, rig.now);
        EXPECT_TRUE(rig.finished.empty());

        ASSERT_TRUE(rig.video.report_path(1, retry_works ? "nvdec_cpu" : "",
                                          retry_works ? "" : "hardware_unavailable", false));
        rig.apply.tick(std::nullopt, rig.now);
        rig.apply.tick(std::nullopt, rig.now);
        EXPECT_EQ(rig.restarts, 2);
        EXPECT_EQ(rig.status("path"), retry_works ? "applied" : "failed");
        EXPECT_EQ(rig.finished.size(), 1U);
        EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"),
                  retry_works ? "decode_failed" : "hardware_unavailable");
    }
    // An explicit profile gets no replacement session, so it fails at once.
    Rig rig{false};
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
    ASSERT_TRUE(rig.video.set_profile("1280x720@30:h264"));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));
    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 0);
    EXPECT_EQ(rig.status("path"), "failed");
    EXPECT_EQ(rig.finished.size(), 1U);
}

TEST(AutomaticVideo, ACopyPathWithoutTheOfferFailsAsBefore) {
    Rig rig{false};
    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "", "decode_failed", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 0);
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("path.cause"), "");
    // A report during the projection waits for the next start or switch.
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 0);
    EXPECT_EQ(rig.video.begin_phone(std::nullopt), (Offer{k720p30, k480p30}));
    rig.video.end_projection();
    rig.video.begin_projection();
    EXPECT_EQ(rig.video.begin_phone(std::nullopt), (Offer{k1080p60, k720p30, k480p30}));
}

TEST(AutomaticVideo, LiveSwitchesToAndFromTheCopyPathMoveTheOffer) {
    Rig rig{false};
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", "runtime_missing"));
    ASSERT_TRUE(rig.video.report_support("nvdec_cpu", ""));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));

    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 1);
    rig.end_session();
    rig.session({1920, 1080});
    EXPECT_EQ(rig.video.selected_profile(), k1080p60);
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");

    // Back to `automatic`, which is software here: the 1080p60 offer goes.
    ASSERT_TRUE(rig.video.set_path("automatic"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.video.planned_route(), "software");
    EXPECT_EQ(rig.restarts, 2);
    // The display waits on the old stream by these keys.
    EXPECT_EQ(rig.video.status(std::nullopt, true).at("session.profile"), "automatic");
    rig.end_session();
    rig.session({1280, 720});
    EXPECT_EQ(rig.video.selected_profile(), k720p30);
    ASSERT_TRUE(rig.video.report_path(1, "software", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");

    // Between the two hardware paths the offer stays, and so does the session.
    ASSERT_TRUE(rig.video.report_support("gpu_zero_copy", ""));
    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 3);
    rig.end_session();
    rig.session({1920, 1080});
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    ASSERT_TRUE(rig.video.set_path("automatic"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.video.planned_route(), "gpu_zero_copy");
    EXPECT_EQ(rig.restarts, 3);

    // Zero copy fails: software and the baseline. Then nvdec_cpu is chosen,
    // and its own offer does not depend on that failure.
    ASSERT_TRUE(rig.video.report_path(1, "", "import_failed", false));
    ASSERT_TRUE(rig.video.set_path("nvdec_cpu"));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.restarts, 3);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.restarts, 3);
    EXPECT_FALSE(rig.video.automatic_offer_stale());
}

TEST(AutomaticVideo, AFallbackForcesTheKeyframeSoftwareNeeds) {
    Rig rig{false};
    ServiceFixture fixture;
    aa::ipc::ProjectionPolicy policy{};
    policy.ready = true;
    policy.video = &rig.video;
    policy.display = &rig.display;
    policy.apply = &rig.apply;
    aa::ipc::ControlService service{{kSessionUid}, {fixture.credentials, fixture.events, fixture.ids,
                                                    fixture.phones, nullptr, {}, {}, &policy, {}, &rig.margins}};
    const aa::ipc::BusName owner{":1.81"};
    const aa::ipc::BusName name{"org.custom.ConsumerA"};
    fixture.credentials.add_connection(owner, kSessionUid);
    fixture.credentials.set_owner(name, owner);
    ASSERT_TRUE(service.register_consumer(owner, name));
    ASSERT_TRUE(service.report_video_support(owner, "gpu_zero_copy", ""));
    ASSERT_TRUE(service.start_projection(owner));
    rig.session({1920, 1080});
    ASSERT_TRUE(service.request_idr_recovery(owner));
    EXPECT_FALSE(service.consume_forced_keyframe_request());

    ASSERT_TRUE(rig.video.report_path(std::stoull(rig.video.status(std::nullopt, true).at("projection")), "", "import_failed", false));
    ASSERT_TRUE(service.request_idr_recovery(owner));
    EXPECT_TRUE(service.consume_forced_keyframe_request());
    ASSERT_TRUE(rig.video.report_path(std::stoull(rig.video.status(std::nullopt, true).at("projection")), "software", "", false));
    ASSERT_TRUE(service.request_idr_recovery(owner));
    EXPECT_FALSE(service.consume_forced_keyframe_request());
}

TEST(LiveApply, InsetsAndANvdecSwitchAfterZeroCopyBothApplyLive) {
    // Review of #356 P2-4 tested this batch as partial while #354 deferred
    // the path; both parts now apply live.
    Rig rig;
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kZeroCopyVideo));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "gpu_zero_copy", "", false));
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("path"), "switching");
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_TRUE(rig.finished.empty());
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    // The contract's outcome events, partial and next_session included.
    EXPECT_EQ(LiveApply::diagnostic_for("partial").name, "settings_apply_partial");
    EXPECT_FALSE(LiveApply::diagnostic_for("partial").warning);
    EXPECT_EQ(LiveApply::diagnostic_for("next_session").name, "settings_apply_deferred");
    EXPECT_FALSE(LiveApply::diagnostic_for("next_session").warning);
    EXPECT_EQ(LiveApply::diagnostic_for("applied").name, "settings_applied");
    EXPECT_TRUE(LiveApply::diagnostic_for("cancelled").warning);
}

TEST(LiveApply, AWaitingTargetIsScaledToTheStreamRunningWhenItGoesOut) {
    // Review of #356 P2-1 (second round): the target that waits behind the
    // request in flight keeps reference pixels, not the old stream's.
    Rig rig;
    rig.project();  // 1280x720
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    const auto first = rig.sent.back().id;
    rig.insets(700);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 1U);
    // The phone switches to 800x480 before the first request is answered.
    rig.margins.select(ScreenExtent{800, 480});
    rig.video.observe_phone(profiles().back());
    rig.apply.insets_result(first, true, rig.now);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_EQ(rig.sent.back().stream, (ScreenExtent{800, 480}));
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 438, 0}));  // 700 * 800 / 1280
    rig.answer(true);
    EXPECT_EQ(rig.status("outcome"), "applied");

    // The same planned insets confirmed on another stream go out again for
    // the new one.
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    const auto third = rig.sent.back().id;
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 63, 0}));
    EXPECT_EQ(rig.call(), Reply::applying);  // the same target waits
    rig.margins.select(ScreenExtent{1280, 720});
    rig.video.observe_phone(profiles().front());
    rig.apply.insets_result(third, true, rig.now);
    ASSERT_EQ(rig.sent.size(), 4U);
    EXPECT_EQ(rig.sent.back().stream, (ScreenExtent{1280, 720}));
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 100, 0}));
}

TEST(LiveApply, AnEchoOnAnotherStreamDoesNotApplyTheTarget) {
    // #367 round 7 (bot P2): the identical target waits behind a request
    // for 800x480, the phone switches to 1280x720 and the resend fails: an
    // echo for the old stream does not make the part applied.
    Rig rig;
    rig.project({800, 480});
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    const auto third = rig.sent.back().id;
    EXPECT_EQ(rig.call(), Reply::applying);  // the same target waits
    rig.margins.select(ScreenExtent{1280, 720});
    rig.video.observe_phone(profiles().front());
    rig.send_ok = false;
    rig.apply.insets_result(third, true, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_EQ(rig.sent.back().stream, (ScreenExtent{1280, 720}));
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "insets_send_failed");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});

    // Without the queued call: the answer still leaves the target due on
    // the running stream.
    Rig once;
    once.project({800, 480});
    once.insets(100);
    EXPECT_EQ(once.call(), Reply::applying);
    once.margins.select(ScreenExtent{1280, 720});
    once.video.observe_phone(profiles().front());
    once.apply.insets_result(once.sent.back().id, true, once.now);
    ASSERT_EQ(once.sent.size(), 2U);
    EXPECT_EQ(once.sent.back().stream, (ScreenExtent{1280, 720}));
    EXPECT_EQ(once.status("insets"), "pending");
    once.answer(true);
    EXPECT_EQ(once.status("insets"), "applied");

    // Sol round 6: confirmed on 1280x720, the phone switches to 800x480 and
    // a repeat apply's resend (left 125) fails.
    Rig repeat;
    repeat.project();
    repeat.insets(200);
    EXPECT_EQ(repeat.call(), Reply::applying);
    repeat.answer(true);
    EXPECT_EQ(repeat.status("outcome"), "applied");
    repeat.margins.select(ScreenExtent{800, 480});
    repeat.video.observe_phone(profiles().back());
    repeat.send_ok = false;
    EXPECT_EQ(repeat.call(), Reply::applying);
    ASSERT_EQ(repeat.sent.size(), 2U);
    EXPECT_EQ(repeat.sent.back().content, (ScreenInsets{0, 0, 125, 0}));
    repeat.apply.tick(std::nullopt, repeat.now);
    EXPECT_EQ(repeat.status("insets"), "failed");
    EXPECT_EQ(repeat.status("reason"), "insets_send_failed");
    EXPECT_EQ(repeat.finished, (std::vector<std::string>{"applied", "failed"}));
}

TEST(LiveApply, InsetsPlannedBeforeTheStreamStartsGoOutOnceItRuns) {
    // Review of #356 P2-2: the session advertised its screen, no stream yet.
    Rig rig;
    rig.video.begin_projection();
    const auto offer = rig.video.begin_phone(std::nullopt);
    rig.display.begin_phone(std::nullopt);
    ASSERT_TRUE(rig.margins.begin(aa::config::offer_extents(offer)));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);  // never nothing_to_apply
    EXPECT_TRUE(rig.sent.empty());
    EXPECT_EQ(rig.status("insets"), "pending");
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_TRUE(rig.sent.empty());
    rig.video.observe_phone(profiles().front());
    rig.margins.select(ScreenExtent{1280, 720});
    rig.apply.tick(std::nullopt, rig.now + 2s);
    ASSERT_EQ(rig.sent.size(), 1U);
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 200, 0}));
    rig.answer(true);
    EXPECT_EQ(rig.status("outcome"), "applied");

    // No stream within the wait fails the insets.
    Rig late;
    late.video.begin_projection();
    const auto again = late.video.begin_phone(std::nullopt);
    late.display.begin_phone(std::nullopt);
    ASSERT_TRUE(late.margins.begin(aa::config::offer_extents(again)));
    late.insets(200);
    EXPECT_EQ(late.call(), Reply::applying);
    late.apply.tick(std::nullopt, late.now + LiveApply::kStreamWaitTimeout);
    EXPECT_EQ(late.status("insets"), "failed");
    EXPECT_EQ(late.status("reason"), "insets_send_failed");

    // Before the session advertised anything, discovery reads the saved values.
    Rig early;
    early.video.begin_projection();
    static_cast<void>(early.video.begin_phone(std::nullopt));
    early.insets(200);
    EXPECT_EQ(early.call(), Reply::next_session);
}

TEST(LiveApply, APathThatWasNeverReportedCanBeRetried) {
    // Review of #356 P2-3: after path_not_reported the same path is retried.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kPathTimeout);
    EXPECT_EQ(rig.status("reason"), "path_not_reported");
    EXPECT_TRUE(rig.video.path_cause().empty());
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("path"), "switching");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "applied");
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
}

TEST(LiveApply, APathAttemptCutShortInTickCountsAsCancelled) {
    // Review of #356 P3: tick() cancelling a path settles the batch as cancelled.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.video.end_projection();  // the plan is gone before the display reported
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "cancelled");
    EXPECT_EQ(rig.status("outcome"), "cancelled");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"cancelled"});
}

TEST(LiveApply, InsetsWorkNeverOutlivesItsPhoneSession) {
    // Review of #356 round 3, P2-1: waiting and in-flight insets belong to
    // the phone session that was running when they were planned.
    Rig rig;
    rig.video.begin_projection();
    const auto offer = rig.video.begin_phone(std::nullopt);
    rig.display.begin_phone(std::nullopt);
    ASSERT_TRUE(rig.margins.begin(aa::config::offer_extents(offer)));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);  // waits for a stream
    rig.end_session();  // the wired worker exits
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "insets_send_failed");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
    rig.insets(50);
    rig.session();  // the next session advertises 50 and selects a stream
    rig.apply.tick(std::nullopt, rig.now + 2s);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kStreamWaitTimeout);
    EXPECT_TRUE(rig.sent.empty());  // session 1's 200 never reaches session 2
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});

    // A request in flight when its session ends fails before the next call
    // starts its own batch, so the new insets do not queue behind it.
    Rig flight;
    flight.project();
    flight.insets(200);
    EXPECT_EQ(flight.call(), Reply::applying);
    flight.end_session();
    flight.session();
    flight.insets(100);
    EXPECT_EQ(flight.call(), Reply::applying);
    EXPECT_EQ(flight.finished, std::vector<std::string>{"failed"});
    ASSERT_EQ(flight.sent.size(), 2U);
    EXPECT_EQ(flight.sent.back().content, (ScreenInsets{0, 0, 100, 0}));
    flight.answer(true);
    EXPECT_EQ(flight.status("outcome"), "applied");
    EXPECT_EQ(flight.finished, (std::vector<std::string>{"failed", "applied"}));
}

TEST(LiveApply, ANewerCallSupersedesAWaitingTarget) {
    // Review of #356 round 3, P2-2.
    const auto waiting = [](Rig& rig) {
        rig.video.begin_projection();
        const auto offer = rig.video.begin_phone(std::nullopt);
        rig.display.begin_phone(std::nullopt);
        ASSERT_TRUE(rig.margins.begin(aa::config::offer_extents(offer)));
        rig.insets(200);
        EXPECT_EQ(rig.call(), Reply::applying);
        EXPECT_TRUE(rig.sent.empty());
    };
    // (a) The stream starts and a newer call runs before tick(): only the
    // newer insets go out, the older 200 never follows them.
    Rig rig;
    waiting(rig);
    rig.video.observe_phone(profiles().front());
    rig.margins.select(ScreenExtent{1280, 720});
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 1U);
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 100, 0}));
    rig.answer(true);
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_EQ(rig.sent.size(), 1U);
    EXPECT_EQ(rig.status("outcome"), "applied");

    // (b) The consumer reverts to what the phone has: the waiting 200 settles
    // without going out.
    Rig revert;
    waiting(revert);
    revert.insets(0);
    EXPECT_EQ(revert.call(), Reply::applying);
    // Nothing went out, so nothing applied live (round 5 P2-4).
    EXPECT_EQ(revert.status("insets"), "");
    EXPECT_EQ(revert.status("outcome"), "applied");
    revert.video.observe_phone(profiles().front());
    revert.margins.select(ScreenExtent{1280, 720});
    revert.apply.tick(std::nullopt, revert.now + 1s);
    EXPECT_TRUE(revert.sent.empty());
}

TEST(LiveApply, EachPartKeepsItsOwnReason) {
    // Review of #356 round 3, P2-3: a real failure's reason is the batch's,
    // whatever the path switch of the same batch does.
    Rig both;
    ASSERT_TRUE(both.video.set_path(aa::ipc::kZeroCopyVideo));
    both.project();
    ASSERT_TRUE(both.video.report_path(1, "gpu_zero_copy", "", false));
    ASSERT_TRUE(both.video.set_path(aa::ipc::kCopyVideo));
    both.insets(200);
    both.send_ok = false;
    EXPECT_EQ(both.call(), Reply::applying);
    EXPECT_EQ(both.status("insets"), "failed");
    EXPECT_EQ(both.status("path"), "switching");
    ASSERT_TRUE(both.video.report_path(1, "nvdec_cpu", "", false));
    both.apply.tick(std::nullopt, both.now);
    EXPECT_EQ(both.status("outcome"), "failed");
    EXPECT_EQ(both.status("path"), "applied");
    EXPECT_EQ(both.status("reason"), "insets_send_failed");
}

TEST(LiveApply, ARevertWithoutAStreamComparesWithTheConfirmedInsets) {
    // Review of #356 round 3, P3-1: the phone stops its stream on the same
    // link (no link reset) after it confirmed 200 live.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.video.reset_phone_selection();
    rig.margins.select(std::nullopt);
    rig.insets(0);  // what the session advertised
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.sent.size(), 1U);
    rig.video.observe_phone(profiles().front());
    rig.margins.select(ScreenExtent{1280, 720});
    rig.apply.tick(std::nullopt, rig.now + 1s);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 0, 0}));
}

TEST(LiveApply, ACallThatStartsNothingKeepsTheLastStatus) {
    // Review of #356 round 3, P3-2.
    // The request never left the supervisor, so the phone's layout is known.
    Rig rig;
    rig.project();
    rig.insets(200);
    rig.send_ok = false;
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("outcome"), "failed");
    rig.insets(0);  // back to what the phone has
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.status("outcome"), "failed");
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "insets_send_failed");
}

TEST(LiveApply, AnNvdecRequestDuringASwitchAfterZeroCopyIsANewAttempt) {
    // Review of #356 round 4, P2-1 let the running switch finish before the
    // #354 deferral; with the deferral gone the newer path is a new attempt.
    Rig rig;
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kZeroCopyVideo));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "gpu_zero_copy", "", false));
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kSoftwareVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_TRUE(rig.apply.path_switch_waiting());
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_TRUE(rig.apply.path_switch_waiting());
    EXPECT_EQ(rig.video.projection_path(), "nvdec_cpu");
    EXPECT_EQ(rig.status("path"), "switching");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "applied");
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, ARestartReplacesInsetsThatFailedOrWereInFlight) {
    // Review of #356 round 4, P2-2: the restart carries the planned insets.
    // (a) Insets failed while the path still switched.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    rig.send_ok = false;
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("insets"), "failed");
    ASSERT_TRUE(rig.display.set({{"density", "240"}}, std::nullopt));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("insets"), "");
    EXPECT_EQ(rig.status("restart"), "restarting");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.end_session();
    rig.session();
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.status("reason"), "");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});

    // (b) Insets in flight when a restart starts are not shown as cancelled.
    Rig flight;
    flight.project();
    flight.insets(200);
    EXPECT_EQ(flight.call(), Reply::applying);
    ASSERT_TRUE(flight.display.set({{"density", "240"}}, std::nullopt));
    EXPECT_EQ(flight.call(), Reply::applying);
    EXPECT_EQ(flight.status("insets"), "");
    flight.end_session();
    flight.session();
    flight.apply.tick(std::nullopt, flight.now);
    EXPECT_EQ(flight.status("outcome"), "applied");
    EXPECT_EQ(flight.status("insets"), "");
    EXPECT_EQ(flight.finished, std::vector<std::string>{"applied"});
}

// Review of #356 round 5: live insets are reconciled against what the phone is
// known to lay out.
namespace round5 {
// Projecting with an advertised screen but no stream (video stopped).
void advertised_without_stream(Rig& rig) {
    rig.video.begin_projection();
    const auto offer = rig.video.begin_phone(std::nullopt);
    rig.display.begin_phone(std::nullopt);
    ASSERT_TRUE(rig.margins.begin(aa::config::offer_extents(offer)));
    rig.launch = rig.margins.advertised()->screen;
}
void start_stream(Rig& rig) {
    rig.video.observe_phone(profiles().front());
    rig.margins.select(ScreenExtent{1280, 720});
}
} // namespace round5

TEST(LiveApply, ALostEchoLeavesThePhoneUnknownSoARevertIsSent) {
    // P2-1: the phone applied 200 but its echo was lost.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kInsetsTimeout);
    EXPECT_EQ(rig.status("reason"), "insets_not_acknowledged");
    rig.insets(0);  // what the session advertised
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 0, 0}));
    rig.answer(true);
    EXPECT_EQ(rig.status("outcome"), "applied");
    // Known again: the same call is now a no-op.
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
}

TEST(LiveApply, AFailedRequestStillLetsTheNewerTargetGoOut) {
    // P2-2: 200 is refused while 100 waits behind it.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    const auto first = rig.sent.back().id;
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.insets_result(first, false, rig.now);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 100, 0}));
    EXPECT_EQ(rig.status("insets"), "pending");
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, InsetsPlannedForOneLinkNeverGoOutOnTheNext) {
    // P2-3: video stopped, insets wait, the wired link resets in the worker.
    Rig rig;
    round5::advertised_without_stream(rig);
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);
    // #367 round 8: the advertisement counts once a stream runs.
    EXPECT_EQ(rig.status("insets"), "pending");
    round5::start_stream(rig);
    rig.apply.tick(std::nullopt, rig.now + 1s);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");  // the new link lacks them
    EXPECT_TRUE(rig.sent.empty());
    // A request planned on the new link carries it for the worker's check.
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 1U);
    EXPECT_EQ(rig.sent.back().link, 1U);
    // A new phone session starts counting links again.
    rig.end_session();
    rig.session();
    rig.insets(50);
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.sent.back().link, 0U);
}

TEST(LiveApply, RevertingInsetsThatNeverWentOutIsNoLiveWork) {
    // P2-4: insets wait for a stream, then the consumer reverts them. The
    // first call replied applying, so the batch still ends with one event
    // (review of #356 round 8, P3-2), and nothing is sent.
    Rig rig;
    round5::advertised_without_stream(rig);
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.insets(0);
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("insets"), "");
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_TRUE(rig.sent.empty());
}

TEST(LiveApply, ALinkResetUnderConfirmedInsetsFailsThemWithLinkReset) {
    // Review of #356 rounds 6 and 7: one batch applies insets and switches the
    // path; the phone echoes the insets, then USB reconnects while the path
    // still switches and the new link starts from its launch screen. Nothing
    // is sent again: the insets part fails and the consumer applies again.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("path"), "switching");
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.sent.size(), 1U);  // nothing on the new link
    EXPECT_EQ(rig.status("outcome"), "applying");  // the path still switches
    EXPECT_TRUE(rig.finished.empty());
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "applied");
    EXPECT_EQ(rig.status("outcome"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});  // one event
    rig.apply.tick(std::nullopt, rig.now + 10s);
    EXPECT_EQ(rig.finished.size(), 1U);
    EXPECT_EQ(rig.sent.size(), 1U);

    // Calling again sends them on the new link.
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_EQ(rig.sent.back().link, 1U);
    rig.answer(true);
    EXPECT_EQ(rig.status("outcome"), "applied");
}

TEST(LiveApply, APathReportAndALinkResetInOneTurnNeverSettleAsApplied) {
    // Review of #356 round 7: the supervisor reads the worker's link reset
    // before the turn's tick, so the path report from the same turn cannot
    // settle the batch as applied first.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));  // ReportVideoPath (bus)
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);                                // worker status
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
}

TEST(LiveApply, ARestartTakesOverTheInsetsTheOldSessionConfirmed) {
    // Review of #356 round 7: the new session's launch screen is not checked
    // against insets the old session confirmed.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    ASSERT_TRUE(rig.display.set({{"density", "240"}}, std::nullopt));
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("restart"), "restarting");
    EXPECT_EQ(rig.status("insets"), "");  // round 8, P3-1: no stale applied
    rig.insets(0);  // saved before the new session starts, which advertises it
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.end_session();
    rig.session();
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("restart"), "applied");
    EXPECT_EQ(rig.status("insets"), "");  // the restart carried them (round 8, P3-1)
    EXPECT_EQ(rig.status("reason"), "");
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, AnswersAndLinkResetsOnlyRecordTheTickSettles) {
    // Review of #356 round 8, P2-1.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.insets_result(rig.sent.back().id, true, rig.now);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("outcome"), "applying");
    EXPECT_TRUE(rig.finished.empty());
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_TRUE(rig.finished.empty());
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
}

TEST(LiveApply, ALinkResetSettlesTheInsetsAgainstWhatTheNewLinkAdvertised) {
    // #361 (replaces #356 round 8, P2-2): nothing is sent again on the new
    // link; the insets part is applied when the new link advertised the
    // latest target and fails with link_reset otherwise.
    Rig rig;
    rig.insets(200);
    rig.project();  // the session advertises left 200
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 2U);  // the phone was known at 100
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);  // the new link starts at 200 again
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "applied");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.sent.size(), 2U);

    // In flight: the new link advertised the request, so it applied.
    Rig flight;
    flight.project();
    ASSERT_TRUE(flight.video.set_path(aa::ipc::kCopyVideo));
    flight.insets(200);
    EXPECT_EQ(flight.call(), Reply::applying);
    flight.apply.link_reset(flight.now);
    flight.advertise(flight.sent.back().id, flight.now);
    flight.apply.insets_result(flight.sent.back().id, false, flight.now);  // the old link's answer
    flight.apply.tick(std::nullopt, flight.now);
    EXPECT_EQ(flight.status("insets"), "applied");
    EXPECT_EQ(flight.status("reason"), "");
    EXPECT_EQ(flight.call(), Reply::applying);  // the path still switches; nothing new
    EXPECT_EQ(flight.sent.size(), 1U);
    EXPECT_EQ(flight.status("insets"), "applied");  // #367 round 6: stays applied
    // A second relink before the path completes waits for its own
    // advertisement: the path alone does not finish the batch.
    flight.apply.link_reset(flight.now);
    ASSERT_TRUE(flight.video.report_path(1, "nvdec_cpu", "", false));
    flight.apply.tick(std::nullopt, flight.now);
    EXPECT_EQ(flight.status("path"), "applied");
    EXPECT_EQ(flight.status("insets"), "pending");
    EXPECT_TRUE(flight.finished.empty());
    flight.advertise(flight.sent.front().id, flight.now);
    flight.apply.tick(std::nullopt, flight.now);
    EXPECT_EQ(flight.status("insets"), "applied");
    EXPECT_EQ(flight.finished, std::vector<std::string>{"applied"});

    // In flight, but the new link came up with the launch screen.
    Rig launch;
    launch.project();
    ASSERT_TRUE(launch.video.set_path(aa::ipc::kCopyVideo));
    launch.insets(200);
    EXPECT_EQ(launch.call(), Reply::applying);
    launch.apply.link_reset(launch.now);
    launch.advertise(0, launch.now);
    launch.apply.tick(std::nullopt, launch.now);
    EXPECT_EQ(launch.status("insets"), "failed");
    EXPECT_EQ(launch.status("reason"), "link_reset");
    EXPECT_EQ(launch.sent.size(), 1U);
}

TEST(LiveApply, ARelinkWithAnOlderRequestsInsetsIsKnownAndPublished) {
    // #367 round 2: the worker came up on the new link before it read the
    // latest request, so the link advertised an older plan. The worker
    // reports the insets themselves, so the phone's layout stays known.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    const auto older = rig.sent.back().id;
    rig.answer(true);
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 2U);
    rig.apply.link_reset(rig.now);
    rig.advertise(older, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");  // not the latest plan
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.display.status(std::nullopt).at("advertised.content_insets.left"), "200");
    rig.insets(200);  // what the link has
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    ASSERT_EQ(rig.sent.size(), 3U);  // the worker's next link advertises 200
    EXPECT_TRUE(rig.sent.back().discovery_only);
    EXPECT_EQ(rig.sent.back().discovery_content, (ScreenInsets{0, 0, 200, 0}));
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 4U);
    EXPECT_FALSE(rig.sent.back().discovery_only);
    EXPECT_EQ(rig.sent.back().link, 1U);
}

TEST(LiveApply, ReplacedLinkInsetsWaitForItsServiceDiscovery) {
    // #367 round 1: the new link settles the insets only once its service
    // discovery went out; one that never advertises fails with link_reset.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    const auto id = rig.sent.back().id;
    rig.answer(true);
    rig.apply.link_reset(rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "pending");  // the new link is not up yet
    // A second link replaces it before its discovery; that one advertises.
    rig.apply.link_reset(rig.now);
    rig.advertise(id, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.sent.size(), 1U);

    Rig lost;
    lost.project();
    ASSERT_TRUE(lost.video.set_path(aa::ipc::kCopyVideo));
    lost.insets(200);
    EXPECT_EQ(lost.call(), Reply::applying);
    lost.answer(true);
    lost.apply.link_reset(lost.now);
    lost.apply.tick(std::nullopt, lost.now + LiveApply::kStreamWaitTimeout - 1ms);
    EXPECT_EQ(lost.status("insets"), "pending");
    lost.apply.tick(std::nullopt, lost.now + LiveApply::kStreamWaitTimeout);
    EXPECT_EQ(lost.status("insets"), "failed");
    EXPECT_EQ(lost.status("reason"), "link_reset");
    EXPECT_EQ(lost.sent.size(), 1U);
}

TEST(LiveApply, TheAdvertisedScreenFollowsWhatTheNewLinkAdvertised) {
    // #367 round 1: GetDisplayDescription and the reconciler read one
    // advertised screen, the one the current link really advertised.
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    const auto id = rig.sent.back().id;
    rig.answer(true);
    rig.apply.link_reset(rig.now);
    rig.advertise(id, rig.now);
    ASSERT_TRUE(rig.margins.advertised());
    EXPECT_EQ(rig.margins.advertised()->screen.content_insets, (ScreenInsets{0, 0, 200, 0}));
    EXPECT_EQ(rig.display.status(std::nullopt).at("advertised.content_insets.left"), "200");
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    // A later link back on the launch screen.
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);
    EXPECT_FALSE(rig.margins.advertised()->screen.content_insets);
    EXPECT_FALSE(rig.display.status(std::nullopt).contains("advertised.content_insets.left"));
    EXPECT_EQ(rig.call(), Reply::applying);  // sent on this link
    EXPECT_EQ(rig.sent.size(), 2U);
}

namespace round2 {
// Two neighbouring planned values that scale to the same pixels on 800x480.
std::pair<std::uint32_t, std::uint32_t> rounding_twins() {
    const auto at_800 = [](std::uint32_t left) {
        aa::config::Screen screen;
        screen.content_insets = ScreenInsets{0, 0, left, 0};
        return aa::config::scale_screen(screen, {1280, 720}, {800, 480}).content_insets->left;
    };
    std::uint32_t base = 201;
    while (at_800(base) != at_800(base + 1)) ++base;
    return {base, base + 1};
}
} // namespace round2

TEST(LiveApply, APlanThatRoundsToTheRunningInsetsStillMovesTheRelinkTarget) {
    // #367 round 1: on 800x480 two planned values can scale to the same
    // pixels; nothing goes out live, but the next link advertises the plan.
    Rig rig;
    rig.project({800, 480});
    const auto [base, twin] = round2::rounding_twins();
    rig.insets(base);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.insets(twin);
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_TRUE(rig.sent.back().discovery_only);
    EXPECT_EQ(rig.sent.back().discovery_content, (ScreenInsets{0, 0, twin, 0}));
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.sent.size(), 2U);  // only when the target moves
    rig.apply.link_reset(rig.now);
    rig.advertise(rig.sent.back().id, rig.now);
    EXPECT_EQ(rig.margins.advertised()->screen.content_insets, (ScreenInsets{0, 0, twin, 0}));
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
}

TEST(LiveApply, AnOpenBatchSettlesARelinkAgainstARoundedLatestPlan) {
    // Sol round 2 reproducer: a path switch keeps the batch open, the insets
    // were acknowledged at `base`, then `twin` rounds to the same pixels at
    // 800 wide (no live send). A relink advertising `twin` applies them.
    const auto [base, twin] = round2::rounding_twins();
    Rig rig;
    rig.project({800, 480});
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(base);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.insets(twin);
    EXPECT_EQ(rig.call(), Reply::applying);  // the path still switches
    ASSERT_EQ(rig.sent.size(), 2U);
    ASSERT_TRUE(rig.sent.back().discovery_only);
    rig.apply.link_reset(rig.now);
    rig.advertise(rig.sent.back().id, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("reason"), "");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
}

TEST(LiveApply, RepeatedLinkResetsKeepTheFirstDeadline) {
    // Sol round 2 reproducer: a reset every 20 s never extends the wait.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    const auto first = rig.now;
    rig.apply.link_reset(first);
    rig.apply.tick(std::nullopt, first + 20s);
    EXPECT_EQ(rig.status("insets"), "pending");
    rig.apply.link_reset(first + 20s);  // a second relink before discovery
    rig.apply.tick(std::nullopt, first + LiveApply::kStreamWaitTimeout - 1ms);
    EXPECT_EQ(rig.status("insets"), "pending");
    rig.apply.tick(std::nullopt, first + LiveApply::kStreamWaitTimeout);
    EXPECT_EQ(rig.status("insets"), "failed");  // not 20 s + 30 s
    EXPECT_EQ(rig.status("reason"), "link_reset");
}

TEST(LiveApply, ARelinkWaitEndsWithItsPhoneSession) {
    // #367 round 3 (bot P2): the worker exits before the new link's
    // discovery; a replacement worker's reports never confirm the old batch.
    for (const bool tick_between : {true, false}) {
        Rig rig;
        rig.project();
        ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));  // keeps the batch open
        rig.insets(200);
        EXPECT_EQ(rig.call(), Reply::applying);
        ASSERT_EQ(rig.sent.size(), 1U);  // in flight, never answered
        rig.apply.link_reset(rig.now);
        EXPECT_EQ(rig.status("insets"), "pending") << tick_between;
        rig.end_session();  // no advertisement
        if (tick_between) {
            rig.apply.tick(std::nullopt, rig.now);
            EXPECT_EQ(rig.status("insets"), "failed");
            EXPECT_EQ(rig.status("reason"), "link_reset");
        }
        rig.session();  // the replacement worker's phone session
        rig.apply.link_reset(rig.now);
        rig.advertise(rig.sent.front().id, rig.now);  // it even advertises 200
        rig.apply.tick(std::nullopt, rig.now);
        EXPECT_EQ(rig.status("insets"), "failed") << tick_between;
        EXPECT_EQ(rig.status("reason"), "link_reset") << tick_between;
        rig.apply.tick(std::nullopt, rig.now + LiveApply::kStreamWaitTimeout);
        EXPECT_EQ(rig.status("insets"), "failed") << tick_between;
    }
}

TEST(LiveApply, AnIdenticalApplyJoinsTheRelinkWait) {
    // #367 round 4 (bot P2): the same target during the relink wait joins
    // it; it neither replays live nor moves the deadline.
    for (const bool advertises : {true, false}) {
        Rig rig;
        rig.project();
        ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));  // keeps the batch open
        rig.insets(200);
        EXPECT_EQ(rig.call(), Reply::applying);
        rig.answer(true);
        const auto first = rig.now;
        rig.apply.link_reset(first);
        EXPECT_EQ(rig.apply.apply(std::nullopt, true, first + 10s), Reply::applying);
        rig.apply.tick(std::nullopt, first + 10s);
        EXPECT_EQ(rig.sent.size(), 1U) << advertises;  // nothing replayed
        EXPECT_EQ(rig.status("insets"), "pending") << advertises;
        if (advertises) {
            rig.advertise(0, first + 15s);  // the launch screen: a mismatch
            rig.apply.tick(std::nullopt, first + 15s);
        } else {
            rig.apply.tick(std::nullopt, first + LiveApply::kStreamWaitTimeout - 1ms);
            EXPECT_EQ(rig.status("insets"), "pending");
            rig.apply.tick(std::nullopt, first + LiveApply::kStreamWaitTimeout);  // the original deadline
        }
        EXPECT_EQ(rig.status("insets"), "failed") << advertises;
        EXPECT_EQ(rig.status("reason"), "link_reset") << advertises;
        EXPECT_EQ(rig.sent.size(), 1U) << advertises;
    }
}

TEST(LiveApply, ALatestTargetThePhoneAdvertisedIsApplied) {
    // #367 round 5 (bot P2): the relink advertised the launch screen, so
    // the insets part failed while the path still switched; saving the
    // launch insets again makes the latest target what the phone lays out.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));  // pending throughout
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    ASSERT_TRUE(rig.launch.content_insets.value_or(ScreenInsets{}) == ScreenInsets{});
    rig.insets(0);  // the launch screen's insets
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 2U);  // nothing sent live: the worker's next
    EXPECT_TRUE(rig.sent.back().discovery_only);  // link advertises the plan
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("path"), "switching");
    EXPECT_EQ(rig.call(), Reply::applying);  // again: still applied (round 6)
    EXPECT_EQ(rig.status("insets"), "applied");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished.back(), "applied");
}

TEST(LiveApply, AFailedDiscoveryOnlySendIsRetriedAtTheNextTick) {
    // Bot round 2 P3: the worker must still get the latest plan.
    const auto [base, twin] = round2::rounding_twins();
    Rig rig;
    rig.project({800, 480});
    rig.insets(base);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.send_ok = false;  // the handoff channel is full
    rig.insets(twin);
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    ASSERT_EQ(rig.sent.size(), 2U);
    rig.apply.tick(std::nullopt, rig.now);
    ASSERT_EQ(rig.sent.size(), 3U);  // tried again, still failing
    rig.send_ok = true;
    rig.apply.tick(std::nullopt, rig.now);
    ASSERT_EQ(rig.sent.size(), 4U);
    EXPECT_TRUE(rig.sent.back().discovery_only);
    EXPECT_EQ(rig.sent.back().discovery_content, (ScreenInsets{0, 0, twin, 0}));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.sent.size(), 4U);  // delivered: nothing owed

    // Owed while a live request is in flight: it waits for the answer, so
    // it never takes the worker's one request slot.
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 5U);
    EXPECT_FALSE(rig.sent.back().discovery_only);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.sent.size(), 5U);
}

// #367 round 8: one comparison, the target on the running stream against what
// the phone last reported for that stream; an engaged part never disappears.
TEST(LiveApply, AStreamChangeUnderAnEngagedPartKeepsItPending) {
    // Bot P2 (r4890405368): the insets were echoed on 1280x720 while the
    // path switched, then the phone selected 800x480. That echo is no
    // evidence for 800x480, so the part is due again; a relink that then
    // advertises the launch screen fails it.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    rig.margins.select(ScreenExtent{800, 480});
    rig.video.observe_phone(profiles().back());
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "pending");
    ASSERT_EQ(rig.sent.size(), 2U);  // sent again for the running stream
    EXPECT_EQ(rig.sent.back().stream, (ScreenExtent{800, 480}));
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 125, 0}));
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);  // the launch screen
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});

    // The resend's echo on the running stream applies it.
    Rig echo;
    echo.project();
    ASSERT_TRUE(echo.video.set_path(aa::ipc::kCopyVideo));
    echo.insets(200);
    EXPECT_EQ(echo.call(), Reply::applying);
    echo.answer(true);
    echo.margins.select(ScreenExtent{800, 480});
    echo.video.observe_phone(profiles().back());
    echo.apply.tick(std::nullopt, echo.now);
    EXPECT_EQ(echo.status("insets"), "pending");
    echo.answer(true);
    EXPECT_EQ(echo.status("insets"), "applied");
    ASSERT_TRUE(echo.video.report_path(1, "nvdec_cpu", "", false));
    echo.apply.tick(std::nullopt, echo.now);
    EXPECT_EQ(echo.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, ALinkResetAfterAStreamChangeWaitsForTheNewLink) {
    // Independent review of 8a05d2b8: acknowledged on 1280x720, the phone
    // switches to 800x480, then the link resets and the path completes. The
    // batch waits for the new link's advertisement, which lacks the insets.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.margins.select(ScreenExtent{800, 480});
    rig.video.observe_phone(profiles().back());
    rig.apply.tick(std::nullopt, rig.now);
    rig.apply.link_reset(rig.now);
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("path"), "applied");
    EXPECT_EQ(rig.status("insets"), "pending");
    EXPECT_EQ(rig.status("outcome"), "applying");
    EXPECT_TRUE(rig.finished.empty());
    rig.advertise(0, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"failed"});
}

TEST(LiveApply, ARoundedApplyAfterALinkResetIsComparedOnTheRunningStream) {
    // Bot P2 (r4890405372): the relink advertised the launch screen (`base`),
    // failing the insets while the path switched. `twin` scales to the same
    // pixels on 800x480, the stream the new link runs, so it is applied.
    const auto [base, twin] = round2::rounding_twins();
    Rig rig;
    rig.insets(base);
    rig.project({800, 480});  // the session advertises `base`
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    ASSERT_EQ(rig.sent.size(), 1U);
    rig.apply.link_reset(rig.now);
    rig.margins.select(std::nullopt);  // the new link selects its stream again
    rig.video.reset_phone_selection();
    rig.advertise(0, rig.now);
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "pending");  // no stream on the new link yet
    rig.margins.select(ScreenExtent{800, 480});
    rig.video.observe_phone(profiles().back());
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    rig.insets(twin);
    EXPECT_EQ(rig.call(), Reply::applying);  // the path still switches
    ASSERT_EQ(rig.sent.size(), 2U);
    EXPECT_TRUE(rig.sent.back().discovery_only);  // nothing to send live
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("reason"), "");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});
}

TEST(LiveApply, AnEngagedPartWhosePhoneSessionEndsFailsWithLinkReset) {
    // #367 round 8: the session under applied insets ends while the batch is
    // still open (the path switches); the part fails rather than vanishing,
    // and the old target never reaches the next session.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    rig.end_session();
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "link_reset");
    rig.session();
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.sent.size(), 1U);
}

TEST(LiveApply, ANewAttemptSupersedesThePreviousAttemptsFailure) {
    // #367 round 9 (bot P2, r4891457659): A fails to send while the path
    // switches; B goes out on 1280x720 and the phone selects 800x480 before
    // B's echo. B is due again on 800x480; A's failure is obsolete.
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));  // keeps the batch open
    rig.insets(200);
    rig.send_ok = false;
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("insets"), "failed");
    rig.send_ok = true;
    rig.insets(100);
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("insets"), "pending");
    EXPECT_EQ(rig.status("reason"), "");
    ASSERT_EQ(rig.sent.size(), 2U);
    rig.margins.select(ScreenExtent{800, 480});
    rig.video.observe_phone(profiles().back());
    rig.answer(true);  // B's echo for 1280x720
    ASSERT_EQ(rig.sent.size(), 3U);
    EXPECT_EQ(rig.sent.back().stream, (ScreenExtent{800, 480}));
    EXPECT_EQ(rig.sent.back().content, (ScreenInsets{0, 0, 63, 0}));
    EXPECT_EQ(rig.status("insets"), "pending");
    EXPECT_EQ(rig.status("reason"), "");
    rig.answer(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    ASSERT_TRUE(rig.video.report_path(1, "nvdec_cpu", "", false));
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.finished, std::vector<std::string>{"applied"});

    // A failure of the current attempt is kept.
    Rig current;
    current.project();
    ASSERT_TRUE(current.video.set_path(aa::ipc::kCopyVideo));
    current.insets(200);
    EXPECT_EQ(current.call(), Reply::applying);
    current.send_ok = false;
    current.insets(100);
    EXPECT_EQ(current.call(), Reply::applying);  // waits behind 200
    current.answer(true);  // 200's echo; 100 then fails to send
    EXPECT_EQ(current.status("insets"), "failed");
    EXPECT_EQ(current.status("reason"), "insets_send_failed");
}

TEST(LiveApply, ALinkResetOutsideABatchChangesNothing) {
    Rig rig;
    rig.project();
    rig.insets(200);
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.answer(true);
    ASSERT_EQ(rig.finished, std::vector<std::string>{"applied"});
    const auto id = rig.sent.back().id;
    rig.apply.link_reset(rig.now);
    rig.advertise(id, rig.now);  // the new link advertised them
    rig.apply.tick(std::nullopt, rig.now);
    EXPECT_EQ(rig.status("outcome"), "applied");
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.finished.size(), 1U);
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    rig.apply.link_reset(rig.now);
    rig.advertise(0, rig.now);  // the launch screen
    EXPECT_EQ(rig.finished.size(), 1U);
    // The next call sends them on the new link.
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.sent.back().link, 2U);
}

} // namespace
