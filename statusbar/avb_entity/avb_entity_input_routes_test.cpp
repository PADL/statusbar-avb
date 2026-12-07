// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_input_routes.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;
using nanoavb::DynamicAudioMapping;

namespace {

/// Eight clusters of one channel, as a Milan port has them, and a port of mixed clusters.
constexpr std::array<uint16_t, 8> EIGHT_OF_ONE{1, 1, 1, 1, 1, 1, 1, 1};
constexpr std::array<uint16_t, 3> MIXED{2, 1, 4};

constexpr auto mapped(uint16_t stream, uint16_t stream_channel, uint16_t cluster, uint16_t cluster_channel) -> DynamicAudioMapping
{
    return {
        .stream_index = stream, .stream_channel = stream_channel, .cluster_offset = cluster, .cluster_channel = cluster_channel};
}

}  // namespace

TEST(input_routes, a_cluster_channel_is_counted_over_the_clusters_before_it)
{
    EXPECT_TRUE(cluster_channel_ordinal(EIGHT_OF_ONE, mapped(0, 0, 0, 0)) == 0U);
    EXPECT_TRUE(cluster_channel_ordinal(EIGHT_OF_ONE, mapped(0, 0, 7, 0)) == 7U);
    EXPECT_TRUE(cluster_channel_ordinal(MIXED, mapped(0, 0, 0, 1)) == 1U);
    EXPECT_TRUE(cluster_channel_ordinal(MIXED, mapped(0, 0, 1, 0)) == 2U);
    EXPECT_TRUE(cluster_channel_ordinal(MIXED, mapped(0, 0, 2, 3)) == 6U);
    // A cluster the port has not, and a channel its cluster has not.
    EXPECT_FALSE(cluster_channel_ordinal(EIGHT_OF_ONE, mapped(0, 0, 8, 0)).has_value());
    EXPECT_FALSE(cluster_channel_ordinal(EIGHT_OF_ONE, mapped(0, 0, 3, 1)).has_value());
    EXPECT_FALSE(cluster_channel_ordinal(MIXED, mapped(0, 0, 1, 1)).has_value());
}

TEST(input_routes, the_table_names_the_stream_channel_each_cluster_channel_is_mapped_to)
{
    std::array const mappings{mapped(1, 5, 0, 0), mapped(1, 0, 3, 0), mapped(1, 0, 4, 0)};
    auto const sources = input_channel_sources(EIGHT_OF_ONE, 1, mappings);
    EXPECT_EQ(sources[0], 5);
    EXPECT_EQ(sources[3], 0);  // one stream channel may feed two cluster channels
    EXPECT_EQ(sources[4], 0);
    for (size_t const unmapped : {1U, 2U, 5U, 6U, 7U, 8U, 63U}) {
        EXPECT_EQ(sources[unmapped], NO_SOURCE_CHANNEL);
    }
}

TEST(input_routes, a_mapping_the_receive_path_cannot_follow_gives_nothing)
{
    std::array const mappings{
        mapped(0, 2, 0, 0),    // of another stream
        mapped(1, 3, 9, 0),    // of a cluster the port has not
        mapped(1, 255, 1, 0),  // a stream channel past what a table names
        mapped(1, 4, 2, 0)};
    auto const sources = input_channel_sources(EIGHT_OF_ONE, 1, mappings);
    auto expected = no_channel_sources();
    expected[2] = 4;
    EXPECT_TRUE(sources == expected);

    // A port with more cluster channels than the receive path routes: those past it give nothing.
    std::array<uint16_t, 1> const wide{200};
    std::array const far{mapped(0, 1, 0, 63), mapped(0, 2, 0, 64)};
    auto const of_wide = input_channel_sources(wide, 0, far);
    EXPECT_EQ(of_wide[63], 1);
    EXPECT_EQ(std::ranges::count(of_wide, NO_SOURCE_CHANNEL), std::ptrdiff_t{63});
}

TEST(input_routes, a_table_of_each_channel_from_itself_is_in_order_over_the_width_asked)
{
    auto sources = no_channel_sources();
    EXPECT_TRUE(sources_in_order(sources, 0));
    EXPECT_FALSE(sources_in_order(sources, 1));
    for (uint8_t k = 0; k < 8; ++k) {
        sources[k] = k;
    }
    EXPECT_TRUE(sources_in_order(sources, 8));
    EXPECT_TRUE(sources_in_order(sources, 2));
    EXPECT_FALSE(sources_in_order(sources, 9));  // channel 8 is fed by nothing
    std::swap(sources[0], sources[1]);
    EXPECT_FALSE(sources_in_order(sources, 8));
}

TEST(input_routes, the_first_mappings_feed_the_cluster_channels_in_order_from_the_streams_channels)
{
    auto const eight = mappings_in_order(EIGHT_OF_ONE, 1, 8);
    EXPECT_EQ(eight.size(), size_t{8});
    EXPECT_TRUE(eight[0] == mapped(1, 0, 0, 0));
    EXPECT_TRUE(eight[7] == mapped(1, 7, 7, 0));
    EXPECT_TRUE(sources_in_order(input_channel_sources(EIGHT_OF_ONE, 1, eight), 8));

    // A stream of fewer channels than the port, and a port of fewer than the stream.
    EXPECT_EQ(mappings_in_order(EIGHT_OF_ONE, 0, 2).size(), size_t{2});
    EXPECT_EQ(mappings_in_order(std::span{EIGHT_OF_ONE}.first(2), 0, 8).size(), size_t{2});
    EXPECT_TRUE(mappings_in_order(EIGHT_OF_ONE, 0, 0).empty());  // a stream that carries no audio

    // Clusters of more than one channel are filled channel by channel.
    auto const mixed = mappings_in_order(MIXED, 0, 4);
    EXPECT_EQ(mixed.size(), size_t{4});
    EXPECT_TRUE(mixed[1] == mapped(0, 1, 0, 1));
    EXPECT_TRUE(mixed[2] == mapped(0, 2, 1, 0));
    EXPECT_TRUE(mixed[3] == mapped(0, 3, 2, 0));
}

TEST(input_routes, mappings_are_all_of_a_stream_or_not)
{
    std::array const own{mapped(1, 0, 0, 0), mapped(1, 1, 1, 0)};
    std::array const mixed{mapped(1, 0, 0, 0), mapped(0, 1, 1, 0)};
    EXPECT_TRUE(all_of_stream(own, 1));
    EXPECT_FALSE(all_of_stream(own, 0));
    EXPECT_FALSE(all_of_stream(mixed, 1));
    EXPECT_TRUE(all_of_stream({}, 3));
    // A redundant pair's mappings: of the stream or of its peer.
    std::array const pair{mapped(1, 0, 0, 0), mapped(3, 0, 0, 0)};
    EXPECT_TRUE(all_of_stream(pair, 1, 3));
    EXPECT_FALSE(all_of_stream(pair, 1));
    EXPECT_FALSE(all_of_stream(mixed, 1, 3));
}

TEST(input_routes, raw_frames_are_handed_on_by_the_table_with_silence_where_it_names_none)
{
    // Two frames of three channels, two octets a sample: channel c of frame f is {f, c}.
    std::array<uint8_t, 12> const audio{0, 0, 0, 1, 0, 2, 1, 0, 1, 1, 1, 2};
    std::array<uint8_t, 2> const silence{0xEE, 0xFF};
    // Four channels out: from channel 2, from none, from channel 0, from a channel the stream has not.
    std::array<uint8_t, 4> const sources{2, NO_SOURCE_CHANNEL, 0, 3};
    std::array<uint8_t, 32> out{};
    EXPECT_EQ(route_frames(audio, 3, sources, silence, out), size_t{16});
    std::array<uint8_t, 16> const expected{0, 2, 0xEE, 0xFF, 0, 0, 0xEE, 0xFF, 1, 2, 0xEE, 0xFF, 1, 0, 0xEE, 0xFF};
    EXPECT_TRUE(std::ranges::equal(std::span{out}.first(16), expected));
}

TEST(input_routes, raw_frames_that_do_not_fit_or_are_not_whole_are_not_handed_on)
{
    std::array<uint8_t, 12> const audio{};
    std::array<uint8_t, 2> const silence{};
    std::array<uint8_t, 4> const sources{0, 1, 2, NO_SOURCE_CHANNEL};
    std::array<uint8_t, 15> small{};
    EXPECT_EQ(route_frames(audio, 3, sources, silence, small), size_t{0});  // 16 octets needed
    std::array<uint8_t, 16> exact{};
    EXPECT_EQ(route_frames(audio, 3, sources, silence, exact), size_t{16});
    EXPECT_EQ(route_frames(std::span{audio}.first(11), 3, sources, silence, exact), size_t{0});  // a frame cut short
    EXPECT_EQ(route_frames(audio, 0, sources, silence, exact), size_t{0});                       // a stream of no channels
    EXPECT_EQ(route_frames(std::span{audio}.first(0), 3, sources, silence, exact), size_t{0});   // no audio
}

TEST_MAIN(statusbar_avb_entity, avb_entity_input_routes_test)
