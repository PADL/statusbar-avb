/// @file avb_entity_required_test.cpp
/// @brief A Required member has to be given, and holds what it was given.

#include "statusbar/avb_entity/avb_entity_required.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

using statusbar::avb_entity::Required;

namespace {

struct Two
{
    Required<uint32_t> rate;
    Required<int*> sink;
};

template <typename T>
concept MadeFromBoth = requires(int* sink) { T{.rate = 48'000, .sink = sink}; };
template <typename T>
concept MadeWithoutTheSink = requires { T{.rate = 48'000}; };
template <typename T>
concept MadeWithoutTheRate = requires(int* sink) { T{.sink = sink}; };
template <typename T>
concept MadeFromNothing = requires { T{}; };

// A struct of Required members is made only with every one of them given.
static_assert(MadeFromBoth<Two>);
static_assert(!MadeWithoutTheSink<Two>);
static_assert(!MadeWithoutTheRate<Two>);
static_assert(!MadeFromNothing<Two>);
static_assert(!std::is_default_constructible_v<Required<uint32_t>>);
static_assert(!std::is_default_constructible_v<Required<std::optional<uint16_t>>>);
// The entity library's name is core's template, not a second one.
static_assert(std::is_same_v<Required<uint32_t>, statusbar::params::Required<uint32_t>>);

}  // namespace

TEST(required, a_member_holds_what_it_was_given)
{
    int level = 7;
    Two const two{.rate = 48'000, .sink = &level};
    EXPECT_EQ(two.rate.value, uint32_t{48'000});
    EXPECT_TRUE(two.sink.value == &level);
}

TEST(required, a_pointer_member_is_given_no_object_by_name)
{
    Two const two{.rate = 96'000, .sink = nullptr};
    EXPECT_EQ(two.rate.value, uint32_t{96'000});
    EXPECT_TRUE(two.sink.value == nullptr);
}

TEST(required, an_optional_member_is_given_its_empty_value_by_name)
{
    struct One
    {
        Required<std::optional<uint16_t>> index;
    };
    One const none{.index = std::optional<uint16_t>{}};
    One const some{.index = std::optional<uint16_t>{3}};
    EXPECT_FALSE(none.index.value.has_value());
    EXPECT_TRUE(some.index.value == uint16_t{3});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_required_test)
