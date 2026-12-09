// SPDX-License-Identifier: GPL-3.0-or-later
// #221 apply now (contract 1.9.0): takes_effect classes, ApplySettingsNow for
// each class, restart batching and coalescing, the #354 path fallback, and the
// consumer-only control surface.
#include <aa/config/VideoProfiles.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/LiveApply.hpp>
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
    TempDir dir;
    VideoSettings video{dir.path / "video-settings", profiles(), true};
    aa::config::ContentMargins margins{{}, video.margin_offers()};
    DisplaySettings display{dir.path / "display-description", {}, false, margins};
    std::vector<std::pair<ScreenInsets, ScreenInsets>> sent{};
    bool send_ok{true};
    int restarts{};
    bool restart_ok{true};
    std::vector<bool> finished{};
    LiveApply apply{video, display, margins,
                    {[this](ScreenInsets content, ScreenInsets stable) -> aa::core::Result<void> {
                         sent.emplace_back(content, stable);
                         if (!send_ok) return aa::Error{ErrorCode::transport_closed};
                         return {};
                     },
                     [this] {
                         ++restarts;
                         return restart_ok;
                     },
                     [this](bool ok) { finished.push_back(ok); }}};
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
    [[nodiscard]] std::string status(const std::string& key) const {
        const auto all = apply.status();
        const auto found = all.find(key);
        return found == all.end() ? std::string{} : found->second;
    }
};

TEST(LiveApply, ReportsTakesEffectForEveryOptionAndField) {
    using aa::ipc::TakesEffect;
    EXPECT_EQ(aa::ipc::display_field_takes_effect("content_insets.left"), TakesEffect::live);
    EXPECT_EQ(aa::ipc::display_field_takes_effect("stable_content_insets"), TakesEffect::live);
    for (const auto* field : {"density", "real_density", "pixel_aspect_ratio_e4", "width_margin", "height_margin"}) {
        EXPECT_EQ(aa::ipc::display_field_takes_effect(field), TakesEffect::reconnect) << field;
    }
    Rig rig;
    for (const auto& option : rig.video.options(std::nullopt)) {
        EXPECT_EQ(option.at("takes_effect"), option.at("kind") == "path" ? "live_gap" : "reconnect");
    }
    const auto settings = rig.video.status(std::nullopt, false);
    EXPECT_EQ(settings.at("takes_effect.path"), "live_gap");
    EXPECT_EQ(settings.at("takes_effect.profile"), "reconnect");
    const auto description = rig.display.status(std::nullopt);
    EXPECT_EQ(description.at("takes_effect"), "reconnect");
    EXPECT_EQ(description.at("takes_effect.content_insets"), "live");
    EXPECT_EQ(description.at("takes_effect.density"), "reconnect");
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
    EXPECT_EQ(rig.sent[0].first, (ScreenInsets{0, 0, 125, 0}));  // 200 * 800 / 1280
    EXPECT_EQ(rig.sent[0].second, ScreenInsets{});
    EXPECT_EQ(rig.restarts, 0);
    EXPECT_EQ(rig.status("insets"), "pending");
    EXPECT_EQ(rig.status("outcome"), "applying");
    rig.apply.insets_result(true);
    EXPECT_EQ(rig.status("insets"), "applied");
    EXPECT_EQ(rig.status("outcome"), "applied");
    ASSERT_EQ(rig.finished, std::vector<bool>{true});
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
    EXPECT_EQ(rig.finished, std::vector<bool>{false});
    // A late echo changes nothing.
    rig.apply.insets_result(true);
    EXPECT_EQ(rig.status("insets"), "failed");

    rig.send_ok = false;
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("insets"), "failed");
    EXPECT_EQ(rig.status("reason"), "insets_send_failed");
    EXPECT_EQ(rig.finished, (std::vector<bool>{false, false}));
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
    EXPECT_EQ(rig.finished, std::vector<bool>{true});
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
    EXPECT_EQ(rig.finished, std::vector<bool>{false});

    // No report at all times out.
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kSoftwareVideo));
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kPathTimeout);
    EXPECT_EQ(rig.status("reason"), "path_not_reported");
}

TEST(LiveApply, NvdecAfterZeroCopyWaitsForTheNextProjection354) {
    Rig rig;
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kZeroCopyVideo));
    rig.project();
    ASSERT_TRUE(rig.video.report_path(1, "gpu_zero_copy", "", false));
    ASSERT_TRUE(rig.video.set_path(aa::ipc::kCopyVideo));
    EXPECT_EQ(rig.call(), Reply::next_session);
    EXPECT_EQ(rig.video.projection_path(), "gpu_zero_copy");
    EXPECT_FALSE(rig.apply.path_switch_waiting());
    EXPECT_EQ(rig.status("path"), "next_projection");
    EXPECT_EQ(rig.status("reason"), "path_switch_unsupported");
    EXPECT_EQ(rig.status("outcome"), "failed");
    // The next StartProjection plans the saved path; a new consumer starts clean.
    rig.video.end_projection();
    rig.video.begin_projection();
    EXPECT_EQ(rig.video.projection_path(), "nvdec_cpu");
    rig.video.end_consumer();
    EXPECT_FALSE(rig.video.zero_copy_reported());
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
    EXPECT_EQ(rig.finished, std::vector<bool>{true});
    EXPECT_EQ(rig.call(), Reply::nothing_to_apply);
    EXPECT_EQ(rig.restarts, 1);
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
    EXPECT_EQ(rig.finished, std::vector<bool>{true});
}

TEST(LiveApply, RestartFailuresAreReported) {
    Rig rig;
    rig.project();
    ASSERT_TRUE(rig.video.set_profile("800x480@30:h264"));
    rig.restart_ok = false;
    EXPECT_EQ(rig.call(), Reply::applying);
    EXPECT_EQ(rig.status("restart"), "failed");
    EXPECT_EQ(rig.status("reason"), "restart_unavailable");
    EXPECT_EQ(rig.finished, std::vector<bool>{false});

    rig.restart_ok = true;
    EXPECT_EQ(rig.call(), Reply::applying);
    rig.apply.tick(std::nullopt, rig.now + LiveApply::kRestartTimeout);
    EXPECT_EQ(rig.status("restart"), "failed");
    EXPECT_EQ(rig.status("reason"), "restart_timeout");
    EXPECT_EQ(rig.finished, (std::vector<bool>{false, false}));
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
    EXPECT_TRUE(rig.finished.empty());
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

    EXPECT_EQ(service.apply_settings_now(owner).error().code(), ErrorCode::ipc_consumer_rejected);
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

} // namespace
