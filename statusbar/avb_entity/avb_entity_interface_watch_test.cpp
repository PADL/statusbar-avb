// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The entity tools' per-interface watch (avb_entity_interface_watch.hpp), on a
// fake entity and synthetic steady-clock time: each AVB interface's grandmaster
// edge and gPTP lock timeout are its own, and an entity with no per-interface
// surface is watched on interface 0 as before.

#include "statusbar/avb_entity/avb_entity_interface_watch.hpp"

#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

using statusbar::avb_entity::InterfaceWatch;

namespace {

using SteadyTime = std::chrono::steady_clock::time_point;

auto at(int64_t const ms) -> SteadyTime
{
    return SteadyTime{std::chrono::milliseconds{ms}};
}

/// What the watch told an entity: the interface, and true for a grandmaster, false for its loss;
/// a timeout as (interface, nullopt).
struct Told
{
    uint16_t avb_interface{0};
    int kind{0};  ///< 1 grandmaster, 0 lost, -1 timeout
    auto operator==(Told const&) const -> bool = default;
};

/// An entity on two AVB interfaces, its states and grandmasters set by the test.
struct TwoInterfaceEntity
{
    std::array<std::string_view, 2> states{"Down", "Down"};
    std::array<bool, 2> grandmasters{false, false};
    std::vector<Told> told{};

    std::string_view state{"Down"};  ///< the entity's own

    [[nodiscard]] auto avb_interface_count() const -> size_t { return 2; }
    [[nodiscard]] auto state_string() const -> std::string_view { return state; }
    [[nodiscard]] auto state_string(uint16_t const i) const -> std::string_view { return states.at(i); }
    [[nodiscard]] auto has_grandmaster(uint16_t const i) const -> bool { return grandmasters.at(i); }
    void on_gptp_announce(uint16_t const i, statusbar::sm::TimePoint, bool const has)
    {
        told.push_back({.avb_interface = i, .kind = has ? 1 : 0});
    }
    void on_timeout(uint16_t const i, statusbar::sm::TimePoint) { told.push_back({.avb_interface = i, .kind = -1}); }
    // The interface-0 forms the adapters would take for an entity without the indexed ones.
    void on_gptp_announce(statusbar::sm::TimePoint, bool) { told.push_back({.avb_interface = 99, .kind = 2}); }
    void on_timeout(statusbar::sm::TimePoint) { told.push_back({.avb_interface = 99, .kind = 2}); }
};

/// An entity with the interface-0 surface alone, as the tools' entities had before.
struct OneInterfaceEntity
{
    std::string_view state{"Down"};
    bool grandmaster{false};
    std::vector<Told> told{};

    [[nodiscard]] auto state_string() const -> std::string_view { return state; }
    [[nodiscard]] auto has_grandmaster(uint16_t) const -> bool { return grandmaster; }
    void on_gptp_announce(statusbar::sm::TimePoint, bool const has) { told.push_back({.avb_interface = 0, .kind = has ? 1 : 0}); }
    void on_timeout(statusbar::sm::TimePoint) { told.push_back({.avb_interface = 0, .kind = -1}); }
};

}  // namespace

// A grandmaster gained or lost on one interface goes to that interface alone, once per edge.
TEST(interface_watch, a_grandmaster_edge_is_told_to_its_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    TwoInterfaceEntity entity{};
    InterfaceWatch watch{entity, at(0)};
    EXPECT_EQ(watch.count(), uint16_t{2});
    entity.grandmasters[1] = true;
    watch.cycle(at(100));
    watch.cycle(at(200));  // no edge: nothing more
    entity.grandmasters[0] = true;
    entity.grandmasters[1] = false;
    watch.cycle(at(300));
    EXPECT_TRUE(
        entity.told ==
        (std::vector<Told>{{.avb_interface = 1, .kind = 1}, {.avb_interface = 0, .kind = 1}, {.avb_interface = 1, .kind = 0}}));
}

// Milan v1.3 8.3.4: each interface waits for gPTP on its own. One left in Init past the lock timeout
// is told on_timeout, once per timeout; one whose state moved starts its wait again.
TEST(interface_watch, an_interface_left_in_init_times_out_on_its_own)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using Watch = InterfaceWatch<TwoInterfaceEntity>;
    constexpr int64_t TIMEOUT_MS = std::chrono::duration_cast<std::chrono::milliseconds>(Watch::GPTP_LOCK_TIMEOUT).count();
    TwoInterfaceEntity entity{};
    entity.states = {"Init", "Down"};
    Watch watch{entity, at(0)};
    watch.cycle(at(TIMEOUT_MS));  // not past it yet
    EXPECT_TRUE(entity.told.empty());
    entity.states[1] = "Init";  // interface 1 starts its wait now
    watch.cycle(at(TIMEOUT_MS + 1));
    EXPECT_TRUE(entity.told == (std::vector<Told>{{.avb_interface = 0, .kind = -1}}));
    watch.cycle(at(TIMEOUT_MS + 2));  // the wait starts again from the timeout
    EXPECT_EQ(entity.told.size(), size_t{1});
    watch.cycle(at((2 * TIMEOUT_MS) + 2));  // interface 1's first timeout, and interface 0, still in Init, again
    EXPECT_TRUE(
        entity.told ==
        (std::vector<Told>{{.avb_interface = 0, .kind = -1}, {.avb_interface = 0, .kind = -1}, {.avb_interface = 1, .kind = -1}}));
}

// An interface that leaves Init before the timeout is not told one.
TEST(interface_watch, an_interface_that_locks_in_time_is_not_timed_out)
{
    using Watch = InterfaceWatch<TwoInterfaceEntity>;
    constexpr int64_t TIMEOUT_MS = std::chrono::duration_cast<std::chrono::milliseconds>(Watch::GPTP_LOCK_TIMEOUT).count();
    TwoInterfaceEntity entity{};
    entity.states = {"Init", "Init"};
    Watch watch{entity, at(0)};
    entity.states[1] = "Ready";
    watch.cycle(at(1000));
    watch.cycle(at(TIMEOUT_MS + 1));
    EXPECT_TRUE(entity.told == (std::vector<Told>{{.avb_interface = 0, .kind = -1}}));
    watch.cycle(at(1000 + TIMEOUT_MS + 1));  // Ready a whole timeout on: still nothing for interface 1
    EXPECT_TRUE(entity.told == (std::vector<Told>{{.avb_interface = 0, .kind = -1}}));
}

// An entity with no per-interface surface is watched on interface 0 through its own forms.
TEST(interface_watch, an_entity_without_interfaces_is_watched_on_interface_0)
{
    using Watch = InterfaceWatch<OneInterfaceEntity>;
    constexpr int64_t TIMEOUT_MS = std::chrono::duration_cast<std::chrono::milliseconds>(Watch::GPTP_LOCK_TIMEOUT).count();
    OneInterfaceEntity entity{};
    entity.state = "Init";
    Watch watch{entity, at(0)};
    EXPECT_EQ(watch.count(), uint16_t{1});
    entity.grandmaster = true;
    watch.cycle(at(TIMEOUT_MS + 1));
    EXPECT_TRUE(entity.told == (std::vector<Told>{{.avb_interface = 0, .kind = 1}, {.avb_interface = 0, .kind = -1}}));
}

// The link adapters take the indexed forms where the entity has them, and interface 0's where not.
TEST(interface_watch, the_link_adapters_take_the_entitys_own_forms)
{
    using statusbar::avb_entity::entity_link_down;
    using statusbar::avb_entity::entity_link_up;
    struct Indexed
    {
        std::vector<int> seen{};
        void on_link_up(uint16_t const i, statusbar::sm::TimePoint) { seen.push_back(10 + i); }
        void on_link_down(uint16_t const i, statusbar::sm::TimePoint) { seen.push_back(20 + i); }
        void on_link_up(statusbar::sm::TimePoint) { seen.push_back(-1); }
        void on_link_down(statusbar::sm::TimePoint) { seen.push_back(-2); }
    } indexed{};
    entity_link_up(indexed, 1, {});
    entity_link_down(indexed, 1, {});
    EXPECT_TRUE(indexed.seen == (std::vector<int>{11, 21}));
    struct Plain
    {
        std::vector<int> seen{};
        void on_link_up(statusbar::sm::TimePoint) { seen.push_back(1); }
        void on_link_down(statusbar::sm::TimePoint) { seen.push_back(2); }
    } plain{};
    entity_link_up(plain, 0, {});
    entity_link_down(plain, 0, {});
    EXPECT_TRUE(plain.seen == (std::vector<int>{1, 2}));
}

TEST(interface_watch, the_link_speed_is_told_in_the_entitys_own_form)
{
    using statusbar::avb_entity::entity_tell_link_speed;
    struct Told
    {
        uint16_t avb_interface{0};
        uint32_t mbps{0};
        auto operator==(Told const&) const -> bool = default;
    };
    struct Indexed
    {
        std::vector<Told> told{};
        void tell_link_speed(uint16_t const i, uint32_t const mbps) { told.push_back({.avb_interface = i, .mbps = mbps}); }
        void tell_link_speed(uint32_t const mbps) { told.push_back({.avb_interface = 99, .mbps = mbps}); }
    } indexed{};
    entity_tell_link_speed(indexed, 0, 1000);
    entity_tell_link_speed(indexed, 1, 100);
    EXPECT_TRUE(indexed.told == (std::vector<Told>{{.avb_interface = 0, .mbps = 1000}, {.avb_interface = 1, .mbps = 100}}));
    // An entity that takes one speed is told interface 0's, and never another interface's as its own.
    struct Plain
    {
        std::vector<uint32_t> told{};
        void tell_link_speed(uint32_t const mbps) { told.push_back(mbps); }
    } plain{};
    entity_tell_link_speed(plain, 1, 100);
    entity_tell_link_speed(plain, 0, 1000);
    EXPECT_TRUE(plain.told == (std::vector<uint32_t>{1000}));
    struct Deaf
    {
    } deaf{};
    entity_tell_link_speed(deaf, 0, 1000);  // compiles, and tells nothing
}

// The time offset reaches an entity that takes one, and is nothing to one that does not.
TEST(interface_watch, the_time_offset_reaches_an_entity_that_takes_one)
{
    using statusbar::avb_entity::entity_set_interface_time_offset;
    struct Takes
    {
        uint16_t avb_interface{0};
        int64_t offset_ns{0};
        void set_interface_time_offset(uint16_t const i, int64_t const ns) noexcept
        {
            avb_interface = i;
            offset_ns = ns;
        }
    } takes{};
    entity_set_interface_time_offset(takes, 1, -4'200);
    EXPECT_EQ(takes.avb_interface, uint16_t{1});
    EXPECT_EQ(takes.offset_ns, int64_t{-4'200});
    struct Ignores
    {
    } ignores{};
    entity_set_interface_time_offset(ignores, 1, 5);  // compiles to nothing
}

// The time offset as a duration reaches an entity that takes it so, with what the entity says of it; one
// that takes none says nothing against it.
TEST(interface_watch, the_time_offset_as_a_duration_reaches_an_entity_and_its_answer_comes_back)
{
    using statusbar::avb_entity::entity_set_interface_time_offset;
    using statusbar::realtime::Nanoseconds;
    struct Takes
    {
        uint16_t avb_interface{0};
        Nanoseconds offset{0};
        int64_t bare_ns{0};
        [[nodiscard]] auto set_interface_time_offset(uint16_t const i, Nanoseconds const told) noexcept -> statusbar::Status
        {
            if (told > Nanoseconds{1'000'000}) {
                return statusbar::failure(std::errc::result_out_of_range);
            }
            avb_interface = i;
            offset = told;
            return statusbar::success();
        }
        void set_interface_time_offset(uint16_t, int64_t const ns) noexcept { bare_ns = ns; }
    } takes{};
    EXPECT_TRUE(entity_set_interface_time_offset(takes, 1, Nanoseconds{-4'200}).has_value());
    EXPECT_EQ(takes.avb_interface, uint16_t{1});
    EXPECT_TRUE(takes.offset == Nanoseconds{-4'200});
    EXPECT_EQ(takes.bare_ns, int64_t{0});  // the duration went to the form that takes durations
    auto const refused = entity_set_interface_time_offset(takes, 1, Nanoseconds{2'000'000});
    EXPECT_TRUE(!refused.has_value() && refused.error() == std::errc::result_out_of_range);
    EXPECT_TRUE(takes.offset == Nanoseconds{-4'200});
    entity_set_interface_time_offset(takes, 1, int64_t{77});
    EXPECT_EQ(takes.bare_ns, int64_t{77});
    struct Ignores
    {
    } ignores{};
    EXPECT_TRUE(entity_set_interface_time_offset(ignores, 1, Nanoseconds{5}).has_value());
}

// Whether an interface's inputs are usable reaches an entity that gates them, and is nothing to one that does not.
TEST(interface_watch, whether_an_interface_is_usable_reaches_an_entity_that_gates_its_pairs)
{
    using statusbar::avb_entity::entity_set_interface_usable;
    struct Gates
    {
        uint16_t avb_interface{0};
        bool usable{true};
        void set_interface_usable(uint16_t const i, bool const u) noexcept
        {
            avb_interface = i;
            usable = u;
        }
    } gates{};
    entity_set_interface_usable(gates, 1, false);
    EXPECT_EQ(gates.avb_interface, uint16_t{1});
    EXPECT_FALSE(gates.usable);
    entity_set_interface_usable(gates, 1, true);
    EXPECT_TRUE(gates.usable);
    struct Ignores
    {
    } ignores{};
    entity_set_interface_usable(ignores, 1, false);  // compiles to nothing
}

namespace {

/// One change for_each_state_change() told.
struct Change
{
    std::optional<uint16_t> avb_interface{};
    std::string_view from{};
    std::string_view to{};
    auto operator==(Change const&) const -> bool = default;
};

/// What changed from @p before to @p after, in the order told.
auto changes(statusbar::avb_entity::EntityStates const& before, statusbar::avb_entity::EntityStates const& after)
    -> std::vector<Change>
{
    std::vector<Change> told{};
    statusbar::avb_entity::for_each_state_change(
        before, after, [&told](std::optional<uint16_t> const i, std::string_view const from, std::string_view const to) {
            told.push_back({.avb_interface = i, .from = from, .to = to});
        });
    return told;
}

}  // namespace

// The states read at one moment are the entity's own and each interface's, and they stay what was read:
// an interface taken down afterwards does not change them.
TEST(interface_watch, the_states_read_are_those_of_the_moment)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using statusbar::avb_entity::entity_states_of;
    TwoInterfaceEntity entity{};
    entity.state = "Ready";
    entity.states = {"Ready", "Init"};
    auto const read = entity_states_of(entity);
    EXPECT_EQ(read.entity, std::string_view{"Ready"});
    EXPECT_EQ(read.interface_count, uint16_t{2});
    EXPECT_EQ(read.interfaces.at(0), std::string_view{"Ready"});
    EXPECT_EQ(read.interfaces.at(1), std::string_view{"Init"});
    entity.states.at(0) = "Down";  // as a tool's stop does before the final status
    EXPECT_EQ(read.interfaces.at(0), std::string_view{"Ready"});
    EXPECT_TRUE(read != entity_states_of(entity));

    OneInterfaceEntity one{};
    one.state = "Init";
    auto const read_one = entity_states_of(one);
    EXPECT_EQ(read_one.entity, std::string_view{"Init"});
    EXPECT_EQ(read_one.interface_count, uint16_t{1});
    EXPECT_EQ(read_one.interfaces.at(0), std::string_view{"Init"});
}

// A change of the entity's state is told first and with no interface; of an entity on two interfaces each
// interface's change is told with its index, and an interface that did not change is not told.
TEST(interface_watch, each_changed_state_is_told_once_with_its_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using statusbar::avb_entity::entity_states_of;
    TwoInterfaceEntity entity{};
    auto const down = entity_states_of(entity);
    EXPECT_TRUE(changes(down, down).empty());

    entity.states.at(1) = "Init";  // interface 1 alone: the entity's state stays
    auto const one_up = entity_states_of(entity);
    EXPECT_TRUE(changes(down, one_up) == (std::vector<Change>{{.avb_interface = uint16_t{1}, .from = "Down", .to = "Init"}}));

    entity.state = "Ready";
    entity.states = {"Init", "Ready"};
    EXPECT_TRUE(
        changes(one_up, entity_states_of(entity)) ==
        (std::vector<Change>{
            {.avb_interface = std::nullopt, .from = "Down", .to = "Ready"},
            {.avb_interface = uint16_t{0}, .from = "Down", .to = "Init"},
            {.avb_interface = uint16_t{1}, .from = "Init", .to = "Ready"}}));
}

// The one interface of an entity without the indexed forms is not told apart from the entity.
TEST(interface_watch, an_entity_on_one_interface_tells_its_own_state_alone)
{
    using statusbar::avb_entity::entity_states_of;
    OneInterfaceEntity entity{};
    auto const down = entity_states_of(entity);
    entity.state = "Init";
    EXPECT_TRUE(
        changes(down, entity_states_of(entity)) ==
        (std::vector<Change>{{.avb_interface = std::nullopt, .from = "Down", .to = "Init"}}));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_interface_watch_test)
