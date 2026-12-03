// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuFakes.hpp"

#include <aa/consumer/gpu/QualificationAllowlist.hpp>

#include <gtest/gtest.h>

namespace aa::consumer::gpu {
namespace {

LayoutEntry fixed_800() {
    LayoutEntry entry = test::test_entry();
    entry.min_coded_width = entry.max_coded_width = 800;
    entry.min_coded_height = entry.max_coded_height = 480;
    entry.pitch_alignment = 32;
    entry.plane1_row_alignment = entry.chroma_row_alignment = 0;
    entry.allocation_alignment = 1;
    entry.fixed_plane1_offset = 442368;
    entry.fixed_allocation_size = 679936;
    entry.allocation_size_exact = true;
    entry.fingerprint = test::test_platform().canonical();
    return entry;
}

LayoutEntry listed_entry() {
    LayoutEntry entry = test::test_entry();
    entry.fingerprint = test::test_platform().canonical();
    return entry;
}

TEST(QualificationAllowlist, RoundTripsAndEveryEntryIsProvisional) {
    auto approved = listed_entry();
    approved.status = EntryStatus::approved; // a file cannot carry approval
    const auto text = format_qualification_allowlist({approved, fixed_800()});
    const auto parsed = parse_qualification_allowlist(text);
    ASSERT_TRUE(parsed.error.empty()) << parsed.error;
    ASSERT_EQ(parsed.entries.size(), 2U);
    for (const auto& entry : parsed.entries) {
        EXPECT_EQ(entry.status, EntryStatus::provisional);
    }
    EXPECT_EQ(parsed.entries[0].modifier, approved.modifier);
    EXPECT_EQ(parsed.entries[0].fingerprint, approved.fingerprint);
    EXPECT_EQ(parsed.entries[0].max_coded_width, approved.max_coded_width);
    EXPECT_EQ(parsed.entries[1].fixed_plane1_offset, 442368U);

    auto platform = test::test_platform();
    for (auto entry : parsed.entries) {
        entry.fingerprint = platform.canonical();
        const LayoutAllowlist allowlist{{entry}};
        LayoutQuery query{platform, DecoderRoute::v4l2, entry.codec, 8, entry.max_coded_width, entry.max_coded_height};
        EXPECT_EQ(allowlist.find(query).refusal, (Refusal{GpuRefusal::layout_unqualified, "entry_not_approved"}));
        EXPECT_TRUE(allowlist.find_for_qualification_harness(query).layout);
    }
}

TEST(QualificationAllowlist, FixedOffsetsNeedOneSizeAndRoomForBothPlanes) {
    const auto layout = derive_layout(fixed_800(), 800, 480);
    ASSERT_TRUE(layout);
    EXPECT_EQ(layout->pitch, 800U);
    EXPECT_EQ(layout->plane1_offset, 442368U);
    EXPECT_EQ(layout->min_allocation_size, 679936U);
    auto wide = fixed_800();
    wide.max_coded_width = 1280;
    EXPECT_FALSE(derive_layout(wide, 800, 480));
    auto small = fixed_800();
    small.fixed_plane1_offset = 800 * 479;
    EXPECT_FALSE(derive_layout(small, 800, 480));
    auto tight = fixed_800();
    tight.fixed_allocation_size = 442368 + 800 * 239;
    EXPECT_FALSE(derive_layout(tight, 800, 480));
}

TEST(QualificationAllowlist, AnythingUnexpectedYieldsNoEntry) {
    const auto good = format_qualification_allowlist({listed_entry()});
    const auto replaced = [&good](const std::string& from, const std::string& to) {
        std::string text = good;
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        text.replace(at, from.size(), to);
        return parse_qualification_allowlist(text);
    };
    for (const auto& result :
         {parse_qualification_allowlist(""), parse_qualification_allowlist("[entry]\n"),
          parse_qualification_allowlist(std::string{kQualificationAllowlistHeader} + "\n"),
          replaced("[entry]\n", "[entry]\nstatus = approved\n"), replaced("codec = h264", "codec = vp9"),
          replaced("bit_depth = 8", "bit_depth = 10"), replaced("modifier = 0x", "modifier = zz"),
          replaced("coded_width = 1281-1920", "coded_width = 1920-1281"),
          replaced("progress_reserve = 4\n", ""), replaced("progress_reserve = 4", "progress_reserve = 4\nprogress_reserve = 4"),
          replaced("pitch_alignment = 64", "pitch_alignment = 0")}) {
        EXPECT_FALSE(result.error.empty());
        EXPECT_TRUE(result.entries.empty());
    }
    EXPECT_FALSE(load_qualification_allowlist("/nonexistent/allowlist").error.empty());
}

} // namespace
} // namespace aa::consumer::gpu
