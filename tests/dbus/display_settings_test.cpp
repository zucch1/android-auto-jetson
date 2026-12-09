// SPDX-License-Identifier: GPL-3.0-or-later
// #221 phase 4: the consumer's display description. Parsing, how consumer
// fields combine with the operator's --screen-* defaults, the operator rules
// and pane floor, persistence, and the consumer-only control surface.
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/DisplaySettings.hpp>

#include "fakes.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include <gtest/gtest.h>

namespace {

using aa::ErrorCode;
using aa::config::ContentMargins;
using aa::config::Screen;
using aa::config::ScreenExtent;
using aa::config::ScreenInsets;
using aa::ipc::DisplayFields;
using aa::ipc::DisplaySettings;

constexpr ScreenExtent k720{1280, 720};
constexpr ScreenExtent k480{800, 480};
constexpr std::uint32_t kSessionUid = 1000;

struct TempDir final {
    std::filesystem::path path;
    TempDir() {
        auto pattern = (std::filesystem::temp_directory_path() / "aa-display-description-XXXXXX").string();
        if (::mkdtemp(pattern.data()) != nullptr) path = pattern;
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    [[nodiscard]] std::filesystem::path file() const { return path / "display-description"; }
};

std::string read_all(const std::filesystem::path& file) {
    std::ifstream in(file);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The packaged supervisor's default offers: 720p then 480p, or either alone.
ContentMargins default_margins(Screen baseline = {}) {
    return ContentMargins{std::move(baseline), {{k720, k480}, {k720}, {k480}}};
}

TEST(DisplaySettings, ParsesEveryFieldAndRejectsUnknownOrUnsafeValues) {
    const DisplayFields full{
        {"density", "240"}, {"real_density", "210"}, {"pixel_aspect_ratio_e4", "10000"},
        {"width_margin", "0"}, {"height_margin", "0"},
        {"content_insets.top", "10"}, {"content_insets.bottom", "20"},
        {"content_insets.left", "30"}, {"content_insets.right", "40"},
        {"stable_content_insets.top", "1"}, {"stable_content_insets.bottom", "2"},
        {"stable_content_insets.left", "3"}, {"stable_content_insets.right", "4"},
        {"width", "1280"}, {"height", "720"}};
    const auto parsed = DisplaySettings::parse(full);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed.value().density, 240U);
    EXPECT_EQ(parsed.value().content_insets, (ScreenInsets{10, 20, 30, 40}));
    EXPECT_EQ(parsed.value().stable_content_insets, (ScreenInsets{1, 2, 3, 4}));
    EXPECT_EQ(parsed.value().extent, k720);
    EXPECT_EQ(DisplaySettings::canonical(parsed.value()), full);
    EXPECT_TRUE(DisplaySettings::parse({}).value() == DisplaySettings::Request{});
    EXPECT_TRUE(DisplaySettings::parse({{"density", "automatic"}}).value().automatic_density);

    for (const DisplayFields& bad : std::array<DisplayFields, 16>{{
             {{"theme", "1"}},                         // out of scope (#343)
             {{"decoder_additional_depth", "1"}},      // operator only
             {{"margins.top", "1"}},                   // SetContentMargins owns ui margins
             {{"density", "200"}},                     // not a bucket
             {{"density", "Automatic"}},
             {{"real_density", "39"}},
             {{"real_density", "1001"}},
             {{"pixel_aspect_ratio_e4", "4999"}},
             {{"pixel_aspect_ratio_e4", "20001"}},
             {{"real_density", "0210"}},               // canonical decimal only
             {{"real_density", "+210"}},
             {{"real_density", ""}},
             {{"content_insets.top", "1"}, {"width", "1280"}, {"height", "720"}},  // all four sides
             {{"width_margin", "0"}},                   // pixel keys need the stream size
             {{"width", "1280"}, {"height", "720"}},    // and the size needs a pixel key
             {{"width_margin", "0"}, {"width", "0"}, {"height", "720"}},
         }}) {
        EXPECT_EQ(DisplaySettings::parse(bad).error().code(), ErrorCode::invalid_argument)
            << bad.begin()->first << "=" << bad.begin()->second;
    }
}

TEST(DisplaySettings, AutomaticDensityPicksTheNearestBucketTiesDown) {
    EXPECT_EQ(DisplaySettings::automatic_density(40), 120U);
    EXPECT_EQ(DisplaySettings::automatic_density(140), 120U);
    EXPECT_EQ(DisplaySettings::automatic_density(141), 160U);
    EXPECT_EQ(DisplaySettings::automatic_density(200), 160U);
    EXPECT_EQ(DisplaySettings::automatic_density(210), 240U);
    EXPECT_EQ(DisplaySettings::automatic_density(400), 320U);
    EXPECT_EQ(DisplaySettings::automatic_density(1000), 640U);
}

TEST(DisplaySettings, ConsumerFieldsReplaceOperatorFieldsOneByOne) {
    TempDir dir;
    Screen operator_screen;
    operator_screen.density = 240;
    operator_screen.real_density = 210;
    operator_screen.content_insets = ScreenInsets{0, 0, 100, 0};
    auto margins = default_margins(operator_screen);
    DisplaySettings settings{dir.file(), operator_screen, false, margins};
    ASSERT_TRUE(settings.load());
    EXPECT_EQ(settings.planned({}), operator_screen);

    // Insets given at 800x480 are scaled to the 1280x720 reference; density
    // and real density stay the operator's.
    ASSERT_TRUE(settings.set({{"content_insets.top", "0"}, {"content_insets.bottom", "0"},
                              {"content_insets.left", "0"}, {"content_insets.right", "50"},
                              {"width", "800"}, {"height", "480"}}, {}));
    auto planned = settings.planned({});
    EXPECT_EQ(planned.density, 240U);
    EXPECT_EQ(planned.real_density, 210U);
    EXPECT_EQ(planned.content_insets, (ScreenInsets{0, 0, 0, 80}));

    // The next session advertises it, scaled to that session's primary.
    const auto advertised = margins.begin(std::array{k480});
    EXPECT_EQ(advertised.content_insets, (ScreenInsets{0, 0, 0, 50}));
    EXPECT_EQ(advertised.density, 240U);
    const auto status = settings.status({});
    EXPECT_EQ(status.at("request.status"), "active");
    EXPECT_EQ(status.at("takes_effect"), "next_session");
    EXPECT_EQ(status.at("reference.width"), "1280");
    EXPECT_EQ(status.at("default.content_insets.left"), "100");
    EXPECT_EQ(status.at("planned.content_insets.right"), "80");
    EXPECT_EQ(status.at("requested.content_insets.right"), "50");
    EXPECT_EQ(status.at("advertised.width"), "800");
    EXPECT_EQ(status.at("advertised.content_insets.right"), "50");
    EXPECT_EQ(status.at("experimental_geometry"), "false");
    margins.end();
    EXPECT_FALSE(settings.status({}).contains("advertised.width"));

    // An empty request returns every field to the operator value.
    ASSERT_TRUE(settings.set({}, {}));
    EXPECT_EQ(settings.planned({}), operator_screen);
    EXPECT_EQ(settings.status({}).at("request.status"), "none");
    EXPECT_EQ(read_all(dir.file()), "");
}

TEST(DisplaySettings, AutomaticDensityFollowsRealDensityThenTheViewport) {
    TempDir dir;
    auto margins = default_margins();
    DisplaySettings settings{dir.file(), {}, false, margins};
    ASSERT_TRUE(settings.set({{"density", "automatic"}}, {}));
    // No dpi source: the operator density stays.
    EXPECT_EQ(settings.planned({}).density, 160U);
    EXPECT_EQ(settings.planned(aa::ipc::Viewport{1280, 720, 330}).density, 320U);
    settings.begin_phone(aa::ipc::Viewport{1280, 720, 330});
    EXPECT_EQ(margins.begin(std::array{k720, k480}).density, 320U);
    margins.end();
    ASSERT_TRUE(settings.set({{"density", "automatic"}, {"real_density", "220"}}, {}));
    EXPECT_EQ(settings.planned(aa::ipc::Viewport{1280, 720, 330}).density, 240U);
    EXPECT_EQ(settings.status(aa::ipc::Viewport{1280, 720, 330}).at("planned.density"), "240");
}

TEST(DisplaySettings, StreamMarginsAndNonSquarePixelsNeedTheOperatorOptIn) {
    TempDir dir;
    auto margins = default_margins();
    DisplaySettings locked{dir.file(), {}, false, margins};
    const DisplayFields stream{{"height_margin", "240"}, {"width", "1280"}, {"height", "720"}};
    EXPECT_EQ(locked.set(stream, {}).error().code(), ErrorCode::invalid_argument);
    EXPECT_EQ(locked.set({{"pixel_aspect_ratio_e4", "12000"}}, {}).error().code(), ErrorCode::invalid_argument);
    // Square pixels and zero margins are the implemented behaviour.
    EXPECT_TRUE(locked.set({{"pixel_aspect_ratio_e4", "10000"}, {"height_margin", "0"},
                            {"width", "1280"}, {"height", "720"}}, {}));

    auto open_margins = default_margins();
    DisplaySettings opted{dir.path / "opted", {}, true, open_margins};
    ASSERT_TRUE(opted.set(stream, {}));
    EXPECT_EQ(opted.planned({}).height_margin, 240U);
    EXPECT_EQ(open_margins.begin(std::array{k480}).height_margin, 160U);
}

TEST(DisplaySettings, RefusesDescriptionsBelowThePaneFloorOrForUnofferedStreams) {
    TempDir dir;
    auto margins = default_margins();
    DisplaySettings settings{dir.file(), {}, true, margins};
    ASSERT_TRUE(settings.set({{"density", "320"}}, {}));
    // 1/3 of 720 is 240: a 481 px height margin leaves 239.
    EXPECT_EQ(settings.set({{"height_margin", "481"}, {"width", "1280"}, {"height", "720"}}, {}).error().code(),
              ErrorCode::invalid_argument);
    EXPECT_EQ(settings.set({{"width_margin", "1280"}, {"width", "1280"}, {"height", "720"}}, {}).error().code(),
              ErrorCode::invalid_argument);
    EXPECT_EQ(settings.set({{"content_insets.top", "720"}, {"content_insets.bottom", "0"},
                            {"content_insets.left", "0"}, {"content_insets.right", "0"},
                            {"width", "1280"}, {"height", "720"}}, {}).error().code(),
              ErrorCode::invalid_argument);
    EXPECT_EQ(settings.set({{"width_margin", "0"}, {"width", "1920"}, {"height", "1080"}}, {}).error().code(),
              ErrorCode::invalid_argument);
    // A refusal leaves the saved request and the baseline unchanged.
    EXPECT_EQ(settings.planned({}).density, 320U);
    EXPECT_EQ(read_all(dir.file()), "density=320\n");

    // The floor counts stored content margins together with stream margins,
    // in both orders.
    constexpr auto now = ContentMargins::Clock::time_point{};
    ASSERT_TRUE(margins.set({k720, {0, 0, 0, 640}}, now));
    EXPECT_EQ(settings.set({{"width_margin", "400"}, {"width", "1280"}, {"height", "720"}}, {}).error().code(),
              ErrorCode::invalid_argument);
    ASSERT_TRUE(settings.set({{"width_margin", "320"}, {"width", "1280"}, {"height", "720"}}, {}));
    EXPECT_EQ(margins.set({k720, {0, 0, 0, 641}}, now).error().code(), ErrorCode::invalid_argument);
}

TEST(DisplaySettings, PersistsAcrossRestartsAndKeepsAnInapplicableRequestVisible) {
    TempDir dir;
    {
        auto margins = default_margins();
        DisplaySettings settings{dir.file(), {}, true, margins};
        ASSERT_TRUE(settings.set({{"density", "120"}, {"width_margin", "160"},
                                  {"width", "1280"}, {"height", "720"}}, {}));
    }
    EXPECT_EQ(read_all(dir.file()), "density=120\nheight=720\nwidth=1280\nwidth_margin=160\n");
    {
        auto margins = default_margins();
        DisplaySettings reopened{dir.file(), {}, true, margins};
        ASSERT_TRUE(reopened.load());
        EXPECT_EQ(reopened.planned({}).density, 120U);
        EXPECT_EQ(margins.begin(std::array{k720}).width_margin, 160U);
    }
    {
        // The operator dropped --screen-experimental-geometry: the request is
        // kept and reported, and the operator default is advertised.
        auto margins = default_margins();
        DisplaySettings locked{dir.file(), {}, false, margins};
        ASSERT_TRUE(locked.load());
        EXPECT_EQ(locked.planned({}), Screen{});
        EXPECT_EQ(locked.status({}).at("request.status"), "not_applicable");
        EXPECT_EQ(locked.status({}).at("requested.density"), "120");
        EXPECT_EQ(margins.begin(std::array{k720}), Screen{});
    }
    {
        // The operator offers only 800x480 now, so 1280x720 pixels cannot apply.
        ContentMargins margins{{}, {{k480}}};
        DisplaySettings narrowed{dir.file(), {}, true, margins};
        ASSERT_TRUE(narrowed.load());
        EXPECT_EQ(narrowed.status({}).at("request.status"), "not_applicable");
    }
    for (const std::string text : {"density=200\n", "density=120", "bogus=1\n", "density=120\ndensity=160\n",
                                   "=1\n", "real_density=0210\n"}) {
        std::ofstream(dir.file(), std::ios::trunc) << text;
        auto margins = default_margins();
        DisplaySettings broken{dir.file(), {}, true, margins};
        EXPECT_EQ(broken.load().error().code(), ErrorCode::config_invalid) << text;
        EXPECT_EQ(broken.status({}).at("request.status"), "none");
        EXPECT_EQ(broken.planned({}), Screen{});
    }
}

TEST(DisplaySettings, AFailedWriteKeepsThePreviousRequest) {
    TempDir dir;
    auto margins = default_margins();
    DisplaySettings settings{dir.path / "missing" / "display-description", {}, false, margins};
    EXPECT_EQ(settings.set({{"density", "320"}}, {}).error().code(), ErrorCode::transport_io);
    EXPECT_EQ(settings.planned({}), Screen{});
    EXPECT_EQ(settings.status({}).at("request.status"), "none");
}

TEST(DisplaySettings, ContentMarginsStatusReportsTheSessionStreamMargins) {
    Screen screen;
    screen.width_margin = 320;
    auto margins = default_margins(screen);
    static_cast<void>(margins.begin(std::array{k720, k480}));
    margins.select(k480);
    const auto status = margins.status(ContentMargins::Clock::time_point{});
    ASSERT_TRUE(status.effective);
    EXPECT_EQ(status.width_margin, 200U);
    EXPECT_EQ(status.height_margin, 0U);
    // The consumer removes the stream margin for the next session. A live
    // request still counts the running session's margin against the floor:
    // 800 - 200 - 400 leaves 200 = 1/4 of 800; one more pixel is refused.
    ASSERT_TRUE(margins.set_baseline(Screen{}));
    constexpr auto now = ContentMargins::Clock::time_point{};
    EXPECT_EQ(margins.set({k480, {0, 0, 0, 401}}, now).error().code(), ErrorCode::invalid_argument);
    EXPECT_EQ(margins.set({k480, {0, 0, 0, 400}}, now).value(), ContentMargins::Outcome::pending);
}

struct ServiceFixture final {
    aa::ipc::test::FakePeerCredentials credentials{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    aa::ipc::test::RecordingPhoneDirectory phones{};
};

TEST(DisplaySettings, OnlyTheActiveConsumerOnThePackagedSupervisorMayUseIt) {
    TempDir dir;
    ServiceFixture fixture;
    auto margins = default_margins();
    DisplaySettings settings{dir.file(), {}, false, margins};
    aa::ipc::ProjectionPolicy policy{};
    policy.display = &settings;
    aa::ipc::ControlService service{{kSessionUid}, {fixture.credentials, fixture.events, fixture.ids,
                                                    fixture.phones, nullptr, {}, {}, &policy, {}, &margins}};
    aa::ipc::ControlService standalone{{kSessionUid}, {fixture.credentials, fixture.events, fixture.ids,
                                                       fixture.phones, nullptr, {}, {}, nullptr, {}, &margins}};
    EXPECT_EQ(service.capabilities().at("display.description"), "true");
    EXPECT_EQ(service.capabilities().at("display.description.experimental_geometry"), "false");
    EXPECT_FALSE(standalone.capabilities().contains("display.description"));

    const aa::ipc::BusName owner{":1.71"};
    const aa::ipc::BusName same_uid{":1.72"};
    const aa::ipc::BusName wrong_uid{":1.73"};
    const aa::ipc::BusName name{"org.custom.ConsumerA"};
    fixture.credentials.add_connection(owner, kSessionUid);
    fixture.credentials.add_connection(same_uid, kSessionUid);
    fixture.credentials.add_connection(wrong_uid, kSessionUid + 1);
    fixture.credentials.set_owner(name, owner);

    EXPECT_EQ(service.display_description(owner).error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(service.register_consumer(owner, name));
    for (const auto& outsider : {same_uid, wrong_uid}) {
        EXPECT_EQ(service.display_description(outsider).error().code(), ErrorCode::ipc_peer_unauthorized);
        EXPECT_EQ(service.set_display_description(outsider, {{"density", "320"}}).error().code(),
                  ErrorCode::ipc_peer_unauthorized);
    }
    EXPECT_EQ(service.set_display_description(owner, {{"density", "321"}}).error().code(),
              ErrorCode::invalid_argument);
    // density=automatic uses the viewport the consumer reported.
    ASSERT_TRUE(service.set_display_viewport(owner, {1280, 720, 300}));
    ASSERT_TRUE(service.set_display_description(owner, {{"density", "automatic"}}));
    EXPECT_EQ(service.display_description(owner).value().at("planned.density"), "320");
    EXPECT_EQ(service.display_description(owner).value().at("requested.density"), "automatic");

    ASSERT_TRUE(standalone.register_consumer(owner, name));
    EXPECT_EQ(standalone.display_description(owner).error().code(), ErrorCode::session_illegal_transition);
}

} // namespace
