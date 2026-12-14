// SPDX-License-Identifier: GPL-3.0-or-later
// CLI option-parsing regressions for aa-wireless-receiver: compiled under both
// production (AA_WIRELESS_ALLOW_HELPER_BUS_ADDRESS=0) and test-only
// (AA_WIRELESS_ALLOW_HELPER_BUS_ADDRESS=1) configurations (#168).
#include "../../tools/wireless-receiver/Options.hpp"

#include <array>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <utility>

namespace wr = aa::wireless_receiver;

TEST(WirelessReceiverCli, AcceptsBaselinePhoneAndPairingOptions) {
    std::string error;
    const std::array phone_argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1"};
    const auto phone_opts =
        wr::parse_options(static_cast<int>(phone_argv.size()), phone_argv.data(), &error);
    ASSERT_TRUE(phone_opts.has_value());
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(phone_opts->phone.value, 1U);
    EXPECT_FALSE(phone_opts->pairing_only);

    const std::array pairing_argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--pairing-only"};
    const auto pairing_opts =
        wr::parse_options(static_cast<int>(pairing_argv.size()), pairing_argv.data(), &error);
    ASSERT_TRUE(pairing_opts.has_value());
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(pairing_opts->pairing_only);
}

// #173 / #228: the catch-up watermark only acts between the drift high
// watermark (20 ms) and the router's 200 ms late cap; 0 disables catch-up,
// and a nonzero value requires the legacy arrival model (--audio-playout-ms 0).
TEST(WirelessReceiverCli, CatchUpWatermarkAcceptsOnlyEffectiveValues) {
    const auto parse = [](const char *watermark, const char *playout_ms) {
        const std::array argv{"aa-wireless-receiver",          "--store-dir", "/tmp",
                              "--phone-id",                    "1",           "--audio-playout-ms",
                              playout_ms,                      "--audio-catch-up-watermark-ms",
                              watermark};
        return wr::parse_options(static_cast<int>(argv.size()), argv.data());
    };
    for (const auto &[text, value] : {std::pair{"0", 0}, std::pair{"20", 20}, std::pair{"90", 90},
                                      std::pair{"200", 200}}) {
        const auto options = parse(text, "0");
        ASSERT_TRUE(options.has_value()) << text;
        EXPECT_EQ(options->audio_catch_up_watermark_ms, value);
    }
    for (const auto *text : {"1", "19", "201", "1000", "-5", "abc", "90ms", "18446744073709551616"}) {
        EXPECT_FALSE(parse(text, "0").has_value()) << text;
    }
    ASSERT_TRUE(parse("0", "120").has_value());
    EXPECT_FALSE(parse("0", "120")->adaptive_audio);
    EXPECT_FALSE(parse("90", "120").has_value());

    const std::array defaults{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1"};
    const auto options = wr::parse_options(static_cast<int>(defaults.size()), defaults.data());
    ASSERT_TRUE(options.has_value());
    EXPECT_TRUE(options->adaptive_audio);
    EXPECT_EQ(options->audio_catch_up_watermark_ms, 0);
}

// #255: wireless paces video by the phone's timestamps unless told not to.
TEST(WirelessReceiverCli, VideoPacingIsOnByDefaultAndReportedByThePolicy) {
    const auto parse = [](auto... extra) {
        const std::array argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1", extra...};
        return wr::parse_options(static_cast<int>(argv.size()), argv.data());
    };
    ASSERT_TRUE(parse());
    EXPECT_TRUE(parse()->video_pacing);
    EXPECT_TRUE(parse("--video-pacing", "on")->video_pacing);
    EXPECT_FALSE(parse("--video-pacing", "off")->video_pacing);
    EXPECT_FALSE(parse("--video-pacing", "1"));
    EXPECT_FALSE(parse("--video-pacing"));
    const auto policy = [](bool pacing, bool follow, int hold) {
        return aa::tools::media_policy_json("wireless_media_policy", {120, 0, std::nullopt, pacing}, 4,
                                            follow, std::chrono::milliseconds{hold});
    };
    EXPECT_NE(policy(true, true, 120).find("\"video_pacing\":\"phone\"}"), std::string::npos);
    EXPECT_NE(policy(false, true, 120).find("\"video_pacing\":\"arrival\"}"), std::string::npos);
    EXPECT_NE(policy(true, false, 0).find("\"video_pacing\":\"arrival\"}"), std::string::npos);
    EXPECT_FALSE(aa::tools::PlayoutOptions{}.video_pacing); // the wired default
}

// #405: H.264 at 1440p and above is dropped from the offer; an exact list
// that empties fails at startup instead of looping with no video.
TEST(WirelessReceiverCli, PhoneRefusedH264ProfilesAreDroppedAndAnEmptyExactListFails) {
    using C = aa::protocol::VideoCodec;
    std::string error;
    const auto parse = [&error](auto... extra) {
        const std::array argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1", extra...};
        return wr::parse_options(static_cast<int>(argv.size()), argv.data(), &error);
    };
    const auto mixed = parse("--video-profiles", "2560x1440@60:h264,1920x1080@60:h264");
    ASSERT_TRUE(mixed);
    EXPECT_EQ(mixed->video_profiles,
              (std::vector<aa::protocol::VideoProfile>{{1920, 1080, 60}, aa::config::kFallbackVideoProfile}));
    EXPECT_EQ(mixed->dropped_video_profiles, (std::vector<aa::protocol::VideoProfile>{{2560, 1440, 60}}));
    const auto alone = parse("--video-profiles", "2560x1440@60:h264");
    ASSERT_TRUE(alone);
    EXPECT_EQ(alone->video_profiles, (std::vector<aa::protocol::VideoProfile>{aa::config::kFallbackVideoProfile}));
    EXPECT_FALSE(parse("--video-profiles", "2560x1440@60:h264", "--exact-video-profiles"));
    EXPECT_NE(error.find("phones refuse H.264 at 2560x1440"), std::string::npos);
    const auto h265 = parse("--video-profiles", "2560x1440@60:h265", "--exact-video-profiles");
    ASSERT_TRUE(h265);
    EXPECT_EQ(h265->video_profiles, (std::vector<aa::protocol::VideoProfile>{{2560, 1440, 60, C::h265}}));
    EXPECT_TRUE(h265->dropped_video_profiles.empty());
}

// #405 review: dropping a refused profile never changes the screen basis.
// A refused first profile with pixel values is refused at startup; a later
// refused entry leaves the configured geometry exactly as given, even at the
// pane floor.
TEST(WirelessReceiverCli, DroppedProfilesNeverChangeTheScreenBasis) {
    std::string error;
    const auto parse = [&error](auto... extra) {
        const std::array argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1", extra...};
        return wr::parse_options(static_cast<int>(argv.size()), argv.data(), &error);
    };
    EXPECT_FALSE(parse("--video-profiles", "2560x1440@60:h264,1920x1080@60:h264",
                       "--screen-content-insets-left", "1920"));
    EXPECT_NE(error.find("phones refuse that profile"), std::string::npos) << error;
    // Without pixel values there is no basis to keep.
    const auto plain = parse("--video-profiles", "2560x1440@60:h264,1920x1080@60:h264", "--screen-density", "240");
    ASSERT_TRUE(plain);
    EXPECT_EQ(plain->video_profiles.front(), (aa::protocol::VideoProfile{1920, 1080, 60}));
    // Pane floor: a quarter of each stream's width is left.
    const auto floor = parse("--video-profiles", "1920x1080@60:h264,2560x1440@60:h264,800x480@30:h264",
                             "--exact-video-profiles", "--screen-content-insets-left", "1440");
    ASSERT_TRUE(floor) << error;
    EXPECT_EQ(floor->video_profiles,
              (std::vector<aa::protocol::VideoProfile>{{1920, 1080, 60}, {800, 480, 30}}));
    ASSERT_TRUE(floor->screen.content_insets);
    EXPECT_EQ(floor->screen.content_insets->left, 1440u);
    EXPECT_TRUE(wr::invalid_operator_screen(*floor, wr::standalone_margin_offers(*floor)).empty());
}

TEST(WirelessReceiverCli, DiagnosticTimingIsOptIn) {
    const std::array argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1",
                          "--diagnostic-timing"};
    const auto defaults = wr::parse_options(static_cast<int>(argv.size()) - 1, argv.data());
    const auto enabled = wr::parse_options(static_cast<int>(argv.size()), argv.data());
    ASSERT_TRUE(defaults);
    ASSERT_TRUE(enabled);
    EXPECT_FALSE(defaults->diagnostic_timing);
    EXPECT_TRUE(enabled->diagnostic_timing);
}

TEST(WirelessReceiverCli, ManagedModeRequiresExplicitTestFlagAndPairingOnly) {
    const std::array pairing_default{"aa-wireless-receiver", "--store-dir", "/tmp", "--pairing-only"};
    const auto def = wr::parse_options(static_cast<int>(pairing_default.size()), pairing_default.data());
    ASSERT_TRUE(def);
    EXPECT_FALSE(def->test_only_managed_mode);

    const std::array pairing_managed{"aa-wireless-receiver", "--store-dir", "/tmp", "--pairing-only",
                                     "--test-only-managed-mode"};
    const auto managed = wr::parse_options(static_cast<int>(pairing_managed.size()), pairing_managed.data());
    ASSERT_TRUE(managed);
    EXPECT_TRUE(managed->test_only_managed_mode);

    const std::array phone_managed{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1",
                                   "--test-only-managed-mode"};
    EXPECT_FALSE(wr::parse_options(static_cast<int>(phone_managed.size()), phone_managed.data()));
}

TEST(WirelessReceiverCli, VideoMaxUnackedDefaultsToFourAndLogsInPolicy) {
    const auto parse = [](auto... extra) {
        const std::array argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1", extra...};
        return wr::parse_options(static_cast<int>(argv.size()), argv.data());
    };
    ASSERT_TRUE(parse());
    EXPECT_EQ(parse()->video_max_unacked, 4u);
    EXPECT_EQ(parse()->audio_max_unacked, 4u);
    EXPECT_EQ(parse("--audio-max-unacked", "8")->audio_max_unacked, 8u);
    EXPECT_EQ(parse("--video-max-unacked", "1")->video_max_unacked, 1u);
    EXPECT_EQ(parse("--video-max-unacked", "8")->video_max_unacked, 8u);
    for (const auto *bad : {"0", "9", "-1", "abc", "4x"}) {
        EXPECT_FALSE(parse("--video-max-unacked", bad)) << bad;
    }
    EXPECT_FALSE(parse("--video-max-unacked"));
    const auto wireless = aa::tools::media_policy_json(
        "wireless_media_policy", {120, 0, std::nullopt, true}, 4, true,
        std::chrono::milliseconds{120}, 4);
    EXPECT_NE(wireless.find("\"audio_max_unacked\":4,\"video_max_unacked\":4,"), std::string::npos);
    const auto wired = aa::tools::media_policy_json(
        "wired_media_policy", {60, 0, std::nullopt, false}, 1, true,
        std::chrono::milliseconds{60});
    EXPECT_NE(wired.find("\"audio_max_unacked\":1,\"video_max_unacked\":1,"), std::string::npos);
}

#if defined(AA_WIRELESS_ALLOW_HELPER_BUS_ADDRESS) && AA_WIRELESS_ALLOW_HELPER_BUS_ADDRESS

TEST(WirelessReceiverCli, TestBuildAllowsHelperBusAddressOverride) {
    EXPECT_TRUE(wr::kAllowHelperBusAddress);
    EXPECT_NE(std::string_view{wr::usage}.find("--helper-bus-address"), std::string_view::npos);

    std::string error;
    const std::array phone_argv{"aa-wireless-receiver",
                                "--store-dir",
                                "/tmp",
                                "--phone-id",
                                "1",
                                "--helper-bus-address",
                                "unix:path=/tmp/fake-helper"};
    const auto phone_opts =
        wr::parse_options(static_cast<int>(phone_argv.size()), phone_argv.data(), &error);
    ASSERT_TRUE(phone_opts.has_value());
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(phone_opts->helper_address, "unix:path=/tmp/fake-helper");

    const std::array pairing_argv{
        "aa-wireless-receiver", "--store-dir",          "/tmp",
        "--pairing-only",       "--helper-bus-address", "unix:path=/tmp/fake-helper"};
    const auto pairing_opts =
        wr::parse_options(static_cast<int>(pairing_argv.size()), pairing_argv.data(), &error);
    ASSERT_TRUE(pairing_opts.has_value());
    EXPECT_EQ(pairing_opts->helper_address, "unix:path=/tmp/fake-helper");

    const std::array baseline_argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id",
                                   "1"};
    const auto baseline_opts =
        wr::parse_options(static_cast<int>(baseline_argv.size()), baseline_argv.data(), &error);
    ASSERT_TRUE(baseline_opts.has_value());
    EXPECT_TRUE(baseline_opts->helper_address.empty());
}

TEST(WirelessReceiverCli, TestBuildRejectsMalformedHelperBusAddressValue) {
    const std::array missing_val{"aa-wireless-receiver", "--store-dir", "/tmp",
                                 "--phone-id",           "1",           "--helper-bus-address"};
    EXPECT_FALSE(wr::parse_options(static_cast<int>(missing_val.size()), missing_val.data()));

    const std::array flag_as_val{"aa-wireless-receiver", "--store-dir",  "/tmp", "--phone-id", "1",
                                 "--helper-bus-address", "--diagnostics"};
    EXPECT_FALSE(wr::parse_options(static_cast<int>(flag_as_val.size()), flag_as_val.data()));
}

#else

TEST(WirelessReceiverCli, ProductionBuildRejectsHelperBusAddressFlag) {
    EXPECT_FALSE(wr::kAllowHelperBusAddress);
    EXPECT_EQ(std::string_view{wr::usage}.find("--helper-bus-address"), std::string_view::npos);

    std::string error;
    const std::array phone_argv{"aa-wireless-receiver",
                                "--store-dir",
                                "/tmp",
                                "--phone-id",
                                "1",
                                "--helper-bus-address",
                                "unix:path=/tmp/fake-helper"};
    EXPECT_FALSE(wr::parse_options(static_cast<int>(phone_argv.size()), phone_argv.data(), &error));
    EXPECT_NE(error.find("--helper-bus-address is only supported in test builds"),
              std::string::npos);

    error.clear();
    const std::array pairing_argv{
        "aa-wireless-receiver", "--store-dir",          "/tmp",
        "--pairing-only",       "--helper-bus-address", "unix:path=/tmp/fake-helper"};
    EXPECT_FALSE(
        wr::parse_options(static_cast<int>(pairing_argv.size()), pairing_argv.data(), &error));
    EXPECT_NE(error.find("--helper-bus-address is only supported in test builds"),
              std::string::npos);

    error.clear();
    const std::array missing_val{"aa-wireless-receiver", "--store-dir", "/tmp",
                                 "--phone-id",           "1",           "--helper-bus-address"};
    EXPECT_FALSE(
        wr::parse_options(static_cast<int>(missing_val.size()), missing_val.data(), &error));
    EXPECT_NE(error.find("--helper-bus-address is only supported in test builds"),
              std::string::npos);

    error.clear();
    const std::array equals_form{
        "aa-wireless-receiver", "--store-dir", "/tmp",
        "--phone-id",           "1",           "--helper-bus-address=unix:path=/tmp/fake-helper"};
    EXPECT_FALSE(
        wr::parse_options(static_cast<int>(equals_form.size()), equals_form.data(), &error));
    EXPECT_NE(error.find("--helper-bus-address is only supported in test builds"),
              std::string::npos);
}

#endif

// #335: standalone wireless sends options.video_profiles in one fixed order,
// so content margins are checked against that offer alone. The default offer
// (720p, then 800x480) never leads with 800x480, so top 1 / bottom 479 at
// 720p (240 px, then 1 / 319 -> 160 px at 800x480) is a valid pane.
TEST(WirelessReceiverCli, StandaloneMarginsCheckTheOneOfferItSends) {
    using Margins = aa::config::ContentMargins;
    const std::array argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--phone-id", "1"};
    const auto options = wr::parse_options(static_cast<int>(argv.size()), argv.data());
    ASSERT_TRUE(options.has_value());
    const auto offers = wr::standalone_margin_offers(*options);
    ASSERT_EQ(offers, (std::vector<Margins::Offer>{aa::config::offer_extents(options->video_profiles)}));
    EXPECT_EQ(offers.front(), (Margins::Offer{{1280, 720}, {800, 480}}));
    Margins margins{{}, offers};
    const Margins::Geometry tall{{1280, 720}, {1, 479, 0, 0}};
    EXPECT_EQ(margins.set(tall, Margins::Clock::time_point{}).value(), Margins::Outcome::next_session);
    EXPECT_EQ(margins.begin(offers.front())->margins, tall.margins);
}

// #221 phase 4: the supervisor takes the wired receiver's --screen-* flags as
// the operator defaults of the display description, checks them against every
// offer it can send, and hands the worker exactly the screen it advertises.
TEST(WirelessReceiverCli, ScreenFlagsAreTheOperatorDefaultsAndFailClosed) {
    std::string error;
    const std::array argv{"aa-wireless-receiver", "--store-dir", "/tmp", "--pairing-only",
                          "--screen-density", "240", "--screen-real-density", "210",
                          "--screen-content-insets-left", "12", "--screen-content-insets-right", "0",
                          "--screen-content-insets-top", "0", "--screen-content-insets-bottom", "0"};
    const auto options = wr::parse_options(static_cast<int>(argv.size()), argv.data(), &error);
    ASSERT_TRUE(options.has_value()) << error;
    EXPECT_EQ(options->screen.density, 240U);
    EXPECT_EQ(options->screen.real_density, 210U);
    EXPECT_FALSE(options->screen_experimental_geometry);
    const auto offers = wr::standalone_margin_offers(*options);
    EXPECT_EQ(wr::invalid_operator_screen(*options, offers), "");

    const std::array bad_field{"aa-wireless-receiver", "--store-dir", "/tmp", "--pairing-only",
                               "--screen-bogus", "1"};
    EXPECT_FALSE(wr::parse_options(static_cast<int>(bad_field.size()), bad_field.data(), &error));
    EXPECT_NE(error.find("invalid screen field"), std::string::npos);

    // Stream margins need the experimental opt-in, and must keep the pane floor.
    const std::array margin{"aa-wireless-receiver", "--store-dir", "/tmp", "--pairing-only",
                            "--screen-height-margin", "240"};
    auto margined = wr::parse_options(static_cast<int>(margin.size()), margin.data(), &error);
    ASSERT_TRUE(margined.has_value());
    EXPECT_NE(wr::invalid_operator_screen(*margined, offers).find("--screen-experimental-geometry"),
              std::string::npos);
    margined->screen_experimental_geometry = true;
    EXPECT_EQ(wr::invalid_operator_screen(*margined, offers), "");
    margined->screen.height_margin = 481;
    EXPECT_NE(wr::invalid_operator_screen(*margined, offers).find("too small a pane"), std::string::npos);
    margined->screen.density = 200;
    EXPECT_NE(wr::invalid_operator_screen(*margined, offers).find("invalid screen field: density"),
              std::string::npos);
}
