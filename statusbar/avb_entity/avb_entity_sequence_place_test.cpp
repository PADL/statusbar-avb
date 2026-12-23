// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// SequencePlace: AVTPDUs that were lost, timestamps that are wrong and
// timelines that moved, told apart by sequence_num and the receiver's clock.

#include "statusbar/avb_entity/avb_entity_sequence_place.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>

using statusbar::avb_entity::SequencePlace;
using statusbar::realtime::Nanoseconds;

namespace {

constexpr Nanoseconds NOW{1'795'000'000'000'000'000};
constexpr Nanoseconds SPAN{2'000'000};
constexpr Nanoseconds MS{1'000'000};

/// AVTPDU @p k of a stream, received @p k spans after the first, its timestamp off by @p off.
constexpr auto avtpdu(int64_t const k, Nanoseconds const off = Nanoseconds{0}) -> SequencePlace::Told
{
    return {.stream_id = 7, .at = NOW + (SPAN * k) + off, .received = NOW + (SPAN * k), .sequence = static_cast<uint8_t>(k)};
}

}  // namespace

TEST(sequence_place, lost_avtpdus_leave_the_next_in_its_place)
{
    for (int64_t const lost : {int64_t{0}, int64_t{1}, int64_t{5}, int64_t{24}, int64_t{300}, int64_t{1'000'000}}) {
        SequencePlace place{};
        EXPECT_TRUE(place.takes(avtpdu(0), SPAN));
        EXPECT_TRUE(place.takes(avtpdu(1 + lost), SPAN));
    }
}

TEST(sequence_place, a_timestamp_that_jumps_is_a_stray_and_the_next_good_one_is_not)
{
    for (Nanoseconds const off : {MS * 2, MS * 10, MS * 40, MS * 10'000, MS * -2, MS * -10, MS * -10'000}) {
        SequencePlace place{};
        EXPECT_TRUE(place.takes(avtpdu(0), SPAN));
        EXPECT_FALSE(place.takes(avtpdu(1, off), SPAN));
        EXPECT_TRUE(place.due(avtpdu(1, off), SPAN) == avtpdu(1).at);
        EXPECT_TRUE(place.takes(avtpdu(2), SPAN));
    }
}

TEST(sequence_place, three_in_a_row_in_another_place_are_where_the_stream_is)
{
    for (Nanoseconds const off : {MS * 10, MS * 10'000, MS * -10, MS * -10'000}) {
        SequencePlace place{};
        EXPECT_TRUE(place.takes(avtpdu(0), SPAN));
        EXPECT_FALSE(place.takes(avtpdu(1, off), SPAN));
        EXPECT_FALSE(place.takes(avtpdu(3, off), SPAN));  // one lost between them
        EXPECT_TRUE(place.takes(avtpdu(4, off), SPAN));
        EXPECT_TRUE(place.takes(avtpdu(5, off), SPAN));
        EXPECT_FALSE(place.takes(avtpdu(6), SPAN));
    }
}

TEST(sequence_place, strays_that_do_not_go_on_from_each_other_are_no_move)
{
    SequencePlace place{};
    EXPECT_TRUE(place.takes(avtpdu(0), SPAN));
    for (int64_t k = 1; k < 20; ++k) {
        EXPECT_FALSE(place.takes(avtpdu(k, MS * 7 * k), SPAN));
    }
    // Nor are strays with good ones between them.
    for (int64_t k = 20; k < 40; k += 2) {
        EXPECT_TRUE(place.takes(avtpdu(k), SPAN));
        EXPECT_FALSE(place.takes(avtpdu(k + 1, MS * 10), SPAN));
    }
}

TEST(sequence_place, a_wrong_sequence_num_does_not_make_a_good_timestamp_a_stray)
{
    SequencePlace place{};
    EXPECT_TRUE(place.takes(avtpdu(0), SPAN));
    auto wrong = avtpdu(1);
    wrong.sequence = 99;
    wrong.received += MS * 5;  // and late
    EXPECT_TRUE(place.takes(wrong, SPAN));
    EXPECT_TRUE(place.takes(avtpdu(2), SPAN));
    auto restarted = avtpdu(9);  // a talker that begins its count again, after 6 lost
    restarted.sequence = 200;
    EXPECT_TRUE(place.takes(restarted, SPAN));
}

TEST(sequence_place, late_and_early_frames_are_placed_by_their_sequence_num)
{
    SequencePlace place{};
    EXPECT_TRUE(place.takes(avtpdu(250), SPAN));
    auto late = avtpdu(254);  // three lost, and held up on the way
    late.received += MS * 30;
    EXPECT_TRUE(place.takes(late, SPAN));
    EXPECT_TRUE(place.takes(avtpdu(258), SPAN));  // over the wrap, received sooner after the last than it was sent
}

// Audio's AVTPDUs are short: more than 256 are lost in less time than a far timestamp is told by.
TEST(sequence_place, more_lost_than_a_sequence_num_counts_are_counted_with_the_clock)
{
    constexpr Nanoseconds AUDIO{125'000};
    for (int64_t const lost : {int64_t{100}, int64_t{255}, int64_t{256}, int64_t{300}, int64_t{390}}) {
        SequencePlace place{};
        EXPECT_TRUE(place.takes(avtpdu(0), AUDIO));
        SequencePlace::Told const next{
            .stream_id = 7,
            .at = NOW + (AUDIO * (lost + 1)),
            .received = NOW + (AUDIO * (lost + 1)) + MS,  // held up for eight of them
            .sequence = static_cast<uint8_t>(lost + 1)};
        EXPECT_TRUE(place.due(next, AUDIO) == next.at);
        EXPECT_TRUE(place.takes(next, AUDIO));
    }
}

TEST(sequence_place, another_stream_begins_afresh)
{
    SequencePlace place{};
    EXPECT_TRUE(place.takes(avtpdu(0), SPAN));
    auto other = avtpdu(1, MS * 10);
    other.stream_id = 8;
    EXPECT_TRUE(place.due(other, SPAN) == std::nullopt);
    EXPECT_TRUE(place.takes(other, SPAN));
}

TEST(sequence_place, values_that_are_no_time_and_spans_that_are_none)
{
    SequencePlace place{};
    auto none = avtpdu(0);
    none.at = Nanoseconds{std::numeric_limits<int64_t>::min()};
    EXPECT_FALSE(place.takes(none, SPAN));
    EXPECT_TRUE(place.due(none, SPAN) == std::nullopt);
    EXPECT_TRUE(place.takes(avtpdu(0), SPAN));
    none.at = Nanoseconds{std::numeric_limits<int64_t>::max()};
    none.received = none.at;
    EXPECT_FALSE(place.takes(none, SPAN));
    auto no_clock = avtpdu(1);
    no_clock.received = Nanoseconds{std::numeric_limits<int64_t>::min()};
    EXPECT_TRUE(place.takes(no_clock, SPAN));
    EXPECT_TRUE(place.takes(avtpdu(9, MS * 10), Nanoseconds{0}));
    EXPECT_TRUE(place.due(avtpdu(10), Nanoseconds{0}) == std::nullopt);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_sequence_place_test)
