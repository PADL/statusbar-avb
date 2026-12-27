// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avtp/avtp_capture_frame.hpp"

#include "statusbar/avtp/avtp_types.hpp"
#include "statusbar/ieee/ieee_protocols.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

using namespace statusbar::avtp;

TEST(avtp_capture_frame, classic_pcap_magics_in_either_byte_order_are_pcap)
{
    std::array<uint8_t, 4> const little_us{0xD4, 0xC3, 0xB2, 0xA1};  // as a little-endian writer lays it down
    std::array<uint8_t, 4> const big_us{0xA1, 0xB2, 0xC3, 0xD4};
    std::array<uint8_t, 4> const little_ns{0x4D, 0x3C, 0xB2, 0xA1};
    std::array<uint8_t, 4> const big_ns{0xA1, 0xB2, 0x3C, 0x4D};
    EXPECT_TRUE(capture_format_of(little_us) == CaptureFormat::pcap);
    EXPECT_TRUE(capture_format_of(big_us) == CaptureFormat::pcap);
    EXPECT_TRUE(capture_format_of(little_ns) == CaptureFormat::pcap);
    EXPECT_TRUE(capture_format_of(big_ns) == CaptureFormat::pcap);
}

TEST(avtp_capture_frame, a_section_header_block_is_pcapng_and_anything_else_is_unknown)
{
    std::array<uint8_t, 4> const shb{0x0A, 0x0D, 0x0D, 0x0A};
    std::array<uint8_t, 4> const text{'R', 'I', 'F', 'F'};
    std::array<uint8_t, 4> const zeros{};
    EXPECT_TRUE(capture_format_of(shb) == CaptureFormat::pcapng);
    EXPECT_TRUE(capture_format_of(text) == CaptureFormat::unknown);
    EXPECT_TRUE(capture_format_of(zeros) == CaptureFormat::unknown);
}

TEST(avtp_capture_frame, an_untagged_frame_passes_through_unchanged)
{
    std::array<uint8_t, 6> const payload{0x02, 0x80, 0x00, 0x01, 0x02, 0x03};  // an AVTP payload, subtype 0x02
    auto const inner = strip_vlan_tag(statusbar::ieee::protocols::ETHERTYPE_AVTP, payload);
    EXPECT_EQ(inner.ethertype, statusbar::ieee::protocols::ETHERTYPE_AVTP);
    EXPECT_EQ(inner.payload.size(), payload.size());
    EXPECT_EQ(inner.payload.data(), payload.data());
    EXPECT_FALSE(inner.vlan_tag.is_set());
}

// A stream frame on the wire is 802.1Q tagged (SR class A: VID 2, PCP 3). A reader
// that splits at the 14-octet header reports the TPID as the ethertype and the TCI,
// inner ethertype and data as the payload; the tool filtered on the TPID and skipped
// every tagged AVTP frame.
TEST(avtp_capture_frame, a_tagged_frame_yields_the_inner_ethertype_payload_and_tag)
{
    // TCI: PCP 3, DEI 0, VID 2 = 0x6002; then the AVTP ethertype 0x22F0; then the AVTPDU.
    std::array<uint8_t, 8> const payload{0x60, 0x02, 0x22, 0xF0, 0x02, 0x80, 0x00, 0x01};
    auto const inner = strip_vlan_tag(statusbar::ieee::VlanTag::ETHERTYPE, payload);
    EXPECT_EQ(inner.ethertype, statusbar::ieee::protocols::ETHERTYPE_AVTP);
    EXPECT_EQ(inner.payload.size(), 4U);
    EXPECT_EQ(inner.payload[0], 0x02);
    EXPECT_TRUE(inner.vlan_tag.is_set());
    EXPECT_EQ(inner.vlan_tag.get_vid(), 2U);
    EXPECT_EQ(inner.vlan_tag.get_pcp(), 3U);
}

TEST(avtp_capture_frame, a_tag_with_nothing_inside_is_left_alone)
{
    std::array<uint8_t, 3> const short_payload{0x60, 0x02, 0x22};
    auto const inner = strip_vlan_tag(statusbar::ieee::VlanTag::ETHERTYPE, short_payload);
    EXPECT_EQ(inner.ethertype, statusbar::ieee::VlanTag::ETHERTYPE);
    EXPECT_EQ(inner.payload.size(), 3U);
}

// A capture time a tool can use comes back in nanoseconds; the largest one is 2^62 ns.
TEST(avtp_capture_frame, a_capture_time_within_the_limit_is_its_nanoseconds)
{
    EXPECT_TRUE(capture_time_ns(0) == std::optional<int64_t>{0});
    EXPECT_TRUE(capture_time_ns(1'700'000'000'000'000ULL) == std::optional<int64_t>{1'700'000'000'000'000'000LL});
    EXPECT_TRUE(capture_time_ns(CAPTURE_TIME_US_MAX) == std::optional<int64_t>{static_cast<int64_t>(CAPTURE_TIME_US_MAX * 1000)});
    EXPECT_TRUE(static_cast<int64_t>(CAPTURE_TIME_US_MAX * 1000) <= CAPTURE_TIME_NS_MAX);
}

// A pcapng record can carry any 64-bit timestamp. One whose nanoseconds would not fit is refused
// and never scaled: 2^60 microseconds, and the largest number the field holds.
TEST(avtp_capture_frame, a_capture_time_past_the_limit_is_refused)
{
    EXPECT_FALSE(capture_time_ns(CAPTURE_TIME_US_MAX + 1).has_value());
    EXPECT_FALSE(capture_time_ns(uint64_t{1} << 60).has_value());
    EXPECT_FALSE(capture_time_ns(std::numeric_limits<uint64_t>::max()).has_value());
}

// A gPTP timestamp's fields as nanoseconds: the largest count a signed 64 bits holds is taken,
// one more is not, and neither is a seconds field whose nanoseconds pass 64 bits.
TEST(avtp_capture_frame, gptp_fields_are_nanoseconds_only_when_they_fit)
{
    EXPECT_TRUE(gptp_fields_ns(1, 5) == std::optional<int64_t>{1'000'000'005LL});
    EXPECT_TRUE(gptp_fields_ns(9'223'372'036ULL, 854'775'807U) == std::optional<int64_t>{std::numeric_limits<int64_t>::max()});
    EXPECT_FALSE(gptp_fields_ns(9'223'372'036ULL, 854'775'808U).has_value());
    EXPECT_FALSE(gptp_fields_ns(18'446'744'073ULL, 0xFFFFFFFFU).has_value());
    EXPECT_FALSE(gptp_fields_ns((uint64_t{1} << 48) - 1, 0).has_value());
}

// The offset of a gPTP time from the capture time of its Sync, in both directions.
TEST(avtp_capture_frame, a_clock_offset_is_the_gptp_time_less_the_capture_time)
{
    EXPECT_TRUE(capture_clock_offset_ns(10, 500, 2'000'000) == std::optional<int64_t>{8'000'000'500LL});
    EXPECT_TRUE(capture_clock_offset_ns(1, 0, 3'000'000) == std::optional<int64_t>{-2'000'000'000LL});
}

// A captured Follow_Up can carry any 48-bit seconds and 32-bit nanoseconds. A time whose
// nanoseconds pass a signed 64 bits gives no offset, and so does a Sync captured past the limit.
TEST(avtp_capture_frame, a_clock_offset_from_a_time_that_does_not_fit_is_refused)
{
    uint64_t const all_seconds = (uint64_t{1} << 48) - 1;
    EXPECT_FALSE(capture_clock_offset_ns(all_seconds, 0, 0).has_value());
    EXPECT_FALSE(capture_clock_offset_ns(9'223'372'036ULL, 0xFFFFFFFFU, 0).has_value());
    EXPECT_FALSE(capture_clock_offset_ns(18'446'744'073ULL, 0xFFFFFFFFU, 0).has_value());
    EXPECT_FALSE(capture_clock_offset_ns(10, 0, CAPTURE_TIME_US_MAX + 1).has_value());
    EXPECT_TRUE(capture_clock_offset_ns(9'223'372'036ULL, 0, 0) == std::optional<int64_t>{9'223'372'036'000'000'000LL});
}

// A capture time moved by an offset: refused when the capture time is past the limit, when the
// moved time would be before zero, and when the sum would pass 64 bits.
TEST(avtp_capture_frame, a_capture_time_is_moved_by_an_offset_only_when_the_sum_fits)
{
    EXPECT_TRUE(capture_time_with_offset_ns(2'000'000, 8'000'000'500LL) == std::optional<uint64_t>{10'000'000'500ULL});
    EXPECT_TRUE(capture_time_with_offset_ns(3'000'000, -2'000'000'000LL) == std::optional<uint64_t>{1'000'000'000ULL});
    EXPECT_TRUE(capture_time_with_offset_ns(5, 0) == std::optional<uint64_t>{5'000ULL});
    EXPECT_FALSE(capture_time_with_offset_ns(1'000'000, -2'000'000'000LL).has_value());
    EXPECT_FALSE(capture_time_with_offset_ns(CAPTURE_TIME_US_MAX + 1, 0).has_value());
    EXPECT_FALSE(capture_time_with_offset_ns(CAPTURE_TIME_US_MAX, std::numeric_limits<int64_t>::max()).has_value());
}

TEST_MAIN(statusbar_avtp, avtp_capture_frame_test)
