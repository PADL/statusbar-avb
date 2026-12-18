// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_state_carry.hpp"

#include "statusbar/avb_entity/avb_entity_state_dir.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;
using namespace statusbar::atdecc::aem;

namespace {

constexpr uint16_t IN = DESCRIPTOR_STREAM_INPUT;
constexpr uint16_t OUT = DESCRIPTOR_STREAM_OUTPUT;
constexpr uint16_t CONTROL = DESCRIPTOR_CONTROL;

/// A small model: two stream inputs, one stream output, one control.
constexpr std::array<ModelDescriptor, 4> WAS{{
    {.configuration = 0, .type = IN, .index = 0, .hash = 0x10},
    {.configuration = 0, .type = IN, .index = 1, .hash = 0x11},
    {.configuration = 0, .type = OUT, .index = 0, .hash = 0x20},
    {.configuration = 0, .type = CONTROL, .index = 0, .hash = 0x30},
}};

/// WAS with the descriptor at @p at given another hash.
constexpr auto with_changed(size_t const at) -> std::array<ModelDescriptor, 4>
{
    auto now = WAS;
    now[at].hash ^= 0xFFU;
    return now;
}

constexpr std::array<uint16_t, 1> INPUTS{IN};
constexpr std::array<uint16_t, 2> STREAMS{IN, OUT};

auto named(uint16_t const type, uint16_t const index) -> SavedObjectName
{
    std::string const name = "name of " + std::to_string(type) + " " + std::to_string(index);
    return {.descriptor_type = type, .descriptor_index = index, .name = atdecc::aem::AtdeccString{name}};
}

}  // namespace

TEST(state_carry, the_text_is_the_magic_and_one_line_per_descriptor)
{
    std::array<ModelDescriptor, 2> const two{{
        {.configuration = 0, .type = 5, .index = 1, .hash = 0x0123'4567'89AB'CDEFULL},
        {.configuration = 1, .type = 26, .index = 300, .hash = 7},
    }};
    EXPECT_EQ(
        serialize_model_descriptors(two),
        std::string{"statusbar-model-descriptors v1\n0 5 1 0123456789abcdef\n1 26 300 0000000000000007\n"});
    EXPECT_EQ(serialize_model_descriptors({}), std::string{"statusbar-model-descriptors v1\n"});
}

TEST(state_carry, the_text_parses_back_to_what_was_serialized)
{
    auto const parsed = parse_model_descriptors(serialize_model_descriptors(WAS));
    EXPECT_TRUE(parsed.has_value());
    EXPECT_TRUE(std::ranges::equal(*parsed, WAS));
    auto const none = parse_model_descriptors("# a comment\n\nstatusbar-model-descriptors v1\n");
    EXPECT_TRUE(none.has_value() && none->empty());
}

TEST(state_carry, a_text_that_is_not_the_record_fails_whole)
{
    for (std::string_view const bad : {
             "",
             "statusbar-model-descriptors v2\n0 5 1 0123456789abcdef\n",
             "0 5 1 0123456789abcdef\n",
             "statusbar-model-descriptors v1\n0 5 1 123\n",                 // a short hash
             "statusbar-model-descriptors v1\n0 5 1 0123456789abcdef0\n",   // a long one
             "statusbar-model-descriptors v1\n0 5 1 0123456789abcdeg\n",    // not hex
             "statusbar-model-descriptors v1\n0 5 0123456789abcdef\n",      // a field short
             "statusbar-model-descriptors v1\n0 5 1 2 0123456789abcdef\n",  // a field more
             "statusbar-model-descriptors v1\n0 70000 1 0123456789abcdef\n",
             "statusbar-model-descriptors v1\n-1 5 1 0123456789abcdef\n",
             "statusbar-model-descriptors v1\n0 5 1 0123456789abcdef\n0 5 1 0000000000000000\n",  // one descriptor twice
         }) {
        EXPECT_FALSE(parse_model_descriptors(bad).has_value());
    }
}

// A file whose lines name stream inputs fits the new model when every stream input is as it was.
TEST(state_carry, a_kind_fits_when_the_descriptors_of_its_types_are_unchanged)
{
    EXPECT_TRUE(descriptors_unchanged(WAS, WAS, INPUTS));
    EXPECT_TRUE(descriptors_unchanged(WAS, with_changed(2), INPUTS));   // the output changed: not its business
    EXPECT_TRUE(descriptors_unchanged(WAS, with_changed(3), STREAMS));  // nor the control
    EXPECT_FALSE(descriptors_unchanged(WAS, with_changed(0), INPUTS));
    EXPECT_FALSE(descriptors_unchanged(WAS, with_changed(1), INPUTS));
    EXPECT_FALSE(descriptors_unchanged(WAS, with_changed(2), STREAMS));
}

TEST(state_carry, a_kind_fits_a_model_that_gained_descriptors_and_none_that_lost_one)
{
    std::array<ModelDescriptor, 5> more{};
    std::ranges::copy(WAS, more.begin());
    more[4] = {.configuration = 0, .type = IN, .index = 2, .hash = 0x12};
    EXPECT_TRUE(descriptors_unchanged(WAS, more, INPUTS));
    EXPECT_FALSE(descriptors_unchanged(more, WAS, INPUTS));  // input 2 is gone

    // The same descriptor in another configuration is another descriptor.
    auto moved = WAS;
    moved[0].configuration = 1;
    EXPECT_FALSE(descriptors_unchanged(WAS, moved, INPUTS));
}

// Files with no record of their model fit nothing that can be known; a model with no descriptors
// of the types takes whatever there is.
TEST(state_carry, nothing_fits_without_a_record)
{
    EXPECT_FALSE(descriptors_unchanged({}, WAS, INPUTS));
    EXPECT_FALSE(descriptors_unchanged({}, {}, INPUTS));
    std::array<uint16_t, 1> const jacks{DESCRIPTOR_JACK_INPUT};
    EXPECT_TRUE(descriptors_unchanged(WAS, {}, jacks));
    EXPECT_FALSE(descriptors_unchanged(WAS, {}, INPUTS));
}

TEST(state_carry, an_object_is_unchanged_when_every_configuration_has_it_as_it_was)
{
    EXPECT_TRUE(object_unchanged(WAS, WAS, IN, 1));
    EXPECT_TRUE(object_unchanged(WAS, with_changed(0), IN, 1));
    EXPECT_FALSE(object_unchanged(WAS, with_changed(1), IN, 1));
    EXPECT_FALSE(object_unchanged(WAS, WAS, IN, 2));  // the model never had it
    EXPECT_FALSE(object_unchanged(WAS, WAS, CONTROL, 1));
    EXPECT_FALSE(object_unchanged(WAS, {}, IN, 0));
    EXPECT_FALSE(object_unchanged({}, WAS, IN, 0));

    std::array<ModelDescriptor, 2> const two_configurations{{
        {.configuration = 0, .type = IN, .index = 0, .hash = 0x10},
        {.configuration = 1, .type = IN, .index = 0, .hash = 0x40},
    }};
    auto other = two_configurations;
    EXPECT_TRUE(object_unchanged(two_configurations, other, IN, 0));
    other[1].hash = 0x41;
    EXPECT_FALSE(object_unchanged(two_configurations, other, IN, 0));
}

// A name is carried with its object: the group name always, an object's when the object is as it was.
TEST(state_carry, the_names_that_fit_are_those_of_unchanged_objects)
{
    SavedUserNames saved{};
    saved.group = named(0, 6).name;
    saved.objects = {named(IN, 0), named(IN, 1), named(OUT, 0), named(CONTROL, 0), named(CONTROL, 9)};

    auto const all = user_names_that_fit(saved, WAS, WAS);
    EXPECT_TRUE(all.group.has_value() && all.group->value == saved.group->value);
    EXPECT_EQ(all.objects.size(), size_t{4});  // CONTROL 9 was never the model's

    auto const some = user_names_that_fit(saved, WAS, with_changed(1));
    EXPECT_TRUE(some.group.has_value() && some.group->value == saved.group->value);
    EXPECT_EQ(some.objects.size(), size_t{3});
    EXPECT_FALSE(std::ranges::any_of(
        some.objects, [](SavedObjectName const& o) { return o.descriptor_type == IN && o.descriptor_index == 1; }));
    EXPECT_TRUE(some.objects[0].name.value == saved.objects[0].name.value);

    auto const none = user_names_that_fit(saved, {}, WAS);
    EXPECT_FALSE(none.group.has_value());
    EXPECT_TRUE(none.objects.empty());
}

// Every kind of one model is carried one way or the other, and each kind once.
TEST(state_carry, every_kind_of_one_model_has_its_rule)
{
    EXPECT_EQ(ENTITY_STATE_KINDS_CARRIED_WHOLE.size() + 1, ENTITY_STATE_KINDS_OF_ONE_MODEL.size());
    for (auto const kind : ENTITY_STATE_KINDS_OF_ONE_MODEL) {
        auto const whole = std::ranges::count(ENTITY_STATE_KINDS_CARRIED_WHOLE, kind, &EntityStateKindTypes::kind);
        EXPECT_EQ(whole + (kind == ENTITY_STATE_KIND_CARRIED_BY_NAME ? 1 : 0), 1);
    }
    for (auto const& kind : ENTITY_STATE_KINDS_CARRIED_WHOLE) {
        EXPECT_FALSE(kind.types.empty());
    }
}

TEST_MAIN(statusbar_avb_entity, avb_entity_state_carry_test)
