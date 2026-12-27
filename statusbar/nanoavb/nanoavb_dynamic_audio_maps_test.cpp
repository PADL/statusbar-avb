// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_dynamic_audio_maps.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/test/test.hpp"

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <tuple>
#include <vector>

using namespace statusbar::nanoavb;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;

namespace {

/// Room for the mappings of 16 ports of 64 channels: more than the tests below put in.
constexpr DynamicAudioMapRoom ROOM{.total = 1024, .port = 1024};

auto m(uint16_t const stream, uint16_t const stream_ch, uint16_t const cluster, uint16_t const cluster_ch = 0)
    -> DynamicAudioMapping
{
    return {.stream_index = stream, .stream_channel = stream_ch, .cluster_offset = cluster, .cluster_channel = cluster_ch};
}

auto port_of(DynamicAudioMaps const& maps, uint16_t const type, uint16_t const index) -> std::vector<DynamicAudioMapping>
{
    auto const view = maps.port(type, index);
    return {view.begin(), view.end()};
}

/// (port_type, port_index, mapping) of every mapping, as for_each() visits them.
auto visited(DynamicAudioMaps const& maps) -> std::vector<std::tuple<uint16_t, uint16_t, DynamicAudioMapping>>
{
    std::vector<std::tuple<uint16_t, uint16_t, DynamicAudioMapping>> out;
    maps.for_each([&out](uint16_t const type, uint16_t const index, DynamicAudioMapping const& mapping) {
        out.emplace_back(type, index, mapping);
    });
    return out;
}

}  // namespace

TEST(nanoavb_dynamic_audio_maps, a_port_keeps_its_mappings_in_cluster_order_without_duplicates)
{
    DynamicAudioMaps maps{ROOM};
    std::vector<DynamicAudioMapping> const given{m(0, 1, 2), m(1, 0, 0, 1), m(0, 3, 0), m(0, 1, 2), m(0, 0, 0)};
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, given));
    std::vector<DynamicAudioMapping> const ordered{m(0, 0, 0), m(0, 3, 0), m(1, 0, 0, 1), m(0, 1, 2)};
    EXPECT_TRUE(port_of(maps, DESCRIPTOR_STREAM_PORT_INPUT, 0) == ordered);
    EXPECT_EQ(maps.size(), size_t{4});
}

TEST(nanoavb_dynamic_audio_maps, each_port_is_replaced_alone)
{
    DynamicAudioMaps maps{ROOM};
    std::vector<DynamicAudioMapping> const a{m(0, 0, 0), m(0, 1, 1)};
    std::vector<DynamicAudioMapping> const b{m(1, 0, 0)};
    std::vector<DynamicAudioMapping> const c{m(2, 2, 2)};
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 1, b));
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, a));
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, c));
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, c));
    EXPECT_TRUE(port_of(maps, DESCRIPTOR_STREAM_PORT_INPUT, 0) == c);
    EXPECT_TRUE(port_of(maps, DESCRIPTOR_STREAM_PORT_INPUT, 1) == b);
    EXPECT_TRUE(port_of(maps, DESCRIPTOR_STREAM_PORT_OUTPUT, 0) == c);
    EXPECT_TRUE(port_of(maps, DESCRIPTOR_STREAM_PORT_INPUT, 2).empty());

    // Visited by port, input ports before output ports.
    auto const all = visited(maps);
    EXPECT_EQ(all.size(), size_t{3});
    EXPECT_TRUE(all[0] == std::tuple(DESCRIPTOR_STREAM_PORT_INPUT, uint16_t{0}, m(2, 2, 2)));
    EXPECT_TRUE(all[1] == std::tuple(DESCRIPTOR_STREAM_PORT_INPUT, uint16_t{1}, m(1, 0, 0)));
    EXPECT_TRUE(all[2] == std::tuple(DESCRIPTOR_STREAM_PORT_OUTPUT, uint16_t{0}, m(2, 2, 2)));

    // Emptied, the port has nothing; clear() forgets every port.
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 1, {}));
    EXPECT_TRUE(port_of(maps, DESCRIPTOR_STREAM_PORT_INPUT, 1).empty());
    EXPECT_EQ(maps.size(), size_t{2});
    maps.clear();
    EXPECT_EQ(maps.size(), size_t{0});
}

TEST(nanoavb_dynamic_audio_maps, a_set_past_the_capacity_changes_nothing)
{
    DynamicAudioMaps maps{ROOM};
    std::vector<DynamicAudioMapping> full;
    full.reserve(ROOM.total);
    for (uint16_t ch = 0; ch < ROOM.total; ++ch) {
        full.push_back(m(0, 0, 0, ch));
    }
    std::vector<DynamicAudioMapping> const one{m(1, 1, 1)};
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 1, one));
    EXPECT_FALSE(maps.fits(DESCRIPTOR_STREAM_PORT_INPUT, 0, full.size()));
    EXPECT_FALSE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, full));
    EXPECT_EQ(maps.size(), size_t{1});
    EXPECT_TRUE(port_of(maps, DESCRIPTOR_STREAM_PORT_INPUT, 1) == one);

    // In place of the port's own it fits.
    EXPECT_TRUE(maps.fits(DESCRIPTOR_STREAM_PORT_INPUT, 1, full.size()));
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 1, full));
    EXPECT_EQ(maps.size(), ROOM.total);
    EXPECT_FALSE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, one));
}

// A store holds no mapping until it has room, and takes all of it when it is made: room for one
// port's set and for all ports together.
TEST(nanoavb_dynamic_audio_maps, a_store_refuses_a_set_past_a_ports_room_or_past_the_whole_room)
{
    DynamicAudioMaps none;
    EXPECT_FALSE(none.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, std::vector<DynamicAudioMapping>{m(0, 0, 0)}));
    EXPECT_EQ(none.room(), DynamicAudioMapRoom{});

    DynamicAudioMaps maps{DynamicAudioMapRoom{.total = 5, .port = 3}};
    std::vector<DynamicAudioMapping> const three{m(0, 0, 0, 0), m(0, 0, 0, 1), m(0, 0, 0, 2)};
    std::vector<DynamicAudioMapping> const four{m(0, 0, 0, 0), m(0, 0, 0, 1), m(0, 0, 0, 2), m(0, 0, 0, 3)};
    EXPECT_FALSE(maps.fits(DESCRIPTOR_STREAM_PORT_INPUT, 0, four.size()));  // past one port's room
    EXPECT_FALSE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, four));
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, three));  // at it
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, std::vector<DynamicAudioMapping>{m(0, 0, 0), m(0, 1, 0)}));
    EXPECT_EQ(maps.size(), size_t{5});                                                                          // the whole room
    EXPECT_FALSE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 1, std::vector<DynamicAudioMapping>{m(1, 0, 0)}));  // past it
    EXPECT_EQ(maps.size(), size_t{5});
}

// A store made before its owner knows the room takes it once, from the resource it was made with.
TEST(nanoavb_dynamic_audio_maps, a_store_made_first_takes_its_room_when_told_it)
{
    std::pmr::monotonic_buffer_resource arena{};
    DynamicAudioMaps maps{&arena};
    EXPECT_FALSE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, std::vector<DynamicAudioMapping>{m(0, 0, 0)}));
    maps.make_room(DynamicAudioMapRoom{.total = 2, .port = 2});
    EXPECT_EQ(maps.room(), (DynamicAudioMapRoom{.total = 2, .port = 2}));
    EXPECT_TRUE(maps.replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, std::vector<DynamicAudioMapping>{m(0, 0, 0), m(0, 1, 1)}));
    EXPECT_EQ(maps.next().capacity(), size_t{2});
}

//
// The room a model asks for is held to a number before it is taken
//

TEST(nanoavb_dynamic_audio_maps, room_within_a_ceiling_is_left_as_asked)
{
    EXPECT_EQ(room_within(DynamicAudioMapRoom{.total = 5, .port = 3}, 5), (DynamicAudioMapRoom{.total = 5, .port = 3}));
    EXPECT_EQ(room_within(DynamicAudioMapRoom{}, 100), DynamicAudioMapRoom{});
}

TEST(nanoavb_dynamic_audio_maps, room_past_a_ceiling_is_cut_to_it_and_a_port_to_the_whole)
{
    EXPECT_EQ(room_within(DynamicAudioMapRoom{.total = 6, .port = 3}, 5), (DynamicAudioMapRoom{.total = 5, .port = 3}));
    EXPECT_EQ(room_within(DynamicAudioMapRoom{.total = 600, .port = 300}, 5), (DynamicAudioMapRoom{.total = 5, .port = 5}));
    EXPECT_EQ(room_within(DynamicAudioMapRoom{.total = SIZE_MAX, .port = SIZE_MAX}, 0), DynamicAudioMapRoom{});
}

TEST(nanoavb_dynamic_audio_maps, a_store_takes_no_more_room_than_its_owner_s_number)
{
    DynamicAudioMaps maps{std::pmr::get_default_resource()};
    maps.make_room(DynamicAudioMapRoom{.total = SIZE_MAX, .port = SIZE_MAX}, 4);
    EXPECT_EQ(maps.room(), (DynamicAudioMapRoom{.total = 4, .port = 4}));
}

TEST(nanoavb_dynamic_audio_maps, a_model_that_asks_for_half_a_billion_mappings_gets_the_default_room)
{
    DynamicAudioMapRoom const asked{.total = 536'000'000, .port = 33'000'000};
    DynamicAudioMaps const made_with_it{asked};
    EXPECT_EQ(made_with_it.room(), (DynamicAudioMapRoom{.total = MAX_DYNAMIC_AUDIO_MAPPINGS, .port = MAX_DYNAMIC_AUDIO_MAPPINGS}));

    DynamicAudioMaps told_later{std::pmr::get_default_resource()};
    told_later.make_room(asked);
    EXPECT_EQ(told_later.room(), (DynamicAudioMapRoom{.total = MAX_DYNAMIC_AUDIO_MAPPINGS, .port = MAX_DYNAMIC_AUDIO_MAPPINGS}));
}

TEST_MAIN(statusbar_nanoavb, nanoavb_dynamic_audio_maps_test)
