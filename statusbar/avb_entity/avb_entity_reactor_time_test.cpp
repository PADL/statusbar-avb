// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_reactor_time.hpp"

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sm/sm_core.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <limits>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

using RawTimePoint = realtime::MonotonicRawClock::time_point;
using realtime::Nanoseconds;

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t LAST_NS = std::numeric_limits<int64_t>::max();
constexpr RawTimePoint RAW{Nanoseconds{77 * SECOND}};

// A reading of the reactor's clock and its time point are the same instant, both ways.
static_assert(reactor_time(0) == sm::TimePoint{});
static_assert(reactor_ns(reactor_time(5 * SECOND)) == 5 * SECOND);
static_assert(reactor_ns(reactor_time(-1)) == -1);
static_assert(reactor_ns(reactor_time(LAST_NS)) == LAST_NS);
static_assert(reactor_time(5 * SECOND) - reactor_time(3 * SECOND) == std::chrono::seconds{2});

static_assert(reactor_time(LAST_NS) == sm::TimePoint::max());
static_assert(reactor_ns(sm::TimePoint::min()) == std::numeric_limits<int64_t>::min());

/// What an entity was last called with, by which form.
struct Calls
{
    int typed{0};
    int counted{0};
    sm::TimePoint now{};
    int64_t now_ns{0};
    RawTimePoint raw{};
};

/// An entity with the time point forms only.
struct TypedEntity
{
    mutable Calls calls{};
    void tell_cycle_time(sm::TimePoint const now, RawTimePoint const raw) noexcept
    {
        calls = {calls.typed + 1, calls.counted, now, 0, raw};
    }
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, sm::TimePoint const now) const noexcept -> int
    {
        calls = {calls.typed + 1, calls.counted, now, 0, {}};
        return max_ms - 1;
    }
    void end_cycle(sm::TimePoint const now) { calls = {calls.typed + 1, calls.counted, now, 0, {}}; }
};

/// An entity with the older forms only, as one written before the time point forms.
struct CountedEntity
{
    mutable Calls calls{};
    void tell_cycle_time(int64_t const now_ns, RawTimePoint const raw) noexcept
    {
        calls = {calls.typed, calls.counted + 1, {}, now_ns, raw};
    }
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, int64_t const now_ns) const noexcept -> int
    {
        calls = {calls.typed, calls.counted + 1, {}, now_ns, {}};
        return max_ms - 2;
    }
    void end_cycle(int64_t const now_ns) { calls = {calls.typed, calls.counted + 1, {}, now_ns, {}}; }
};

/// An entity with both, as the kit's entities are until the older forms go.
struct BothEntity : TypedEntity
{
    using TypedEntity::end_cycle;
    using TypedEntity::poll_timeout_ms;
    using TypedEntity::tell_cycle_time;
    void tell_cycle_time(int64_t /*now_ns*/, RawTimePoint /*raw*/) noexcept { ++calls.counted; }
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, int64_t /*now_ns*/) const noexcept -> int
    {
        ++calls.counted;
        return max_ms - 2;
    }
    void end_cycle(int64_t /*now_ns*/) { ++calls.counted; }
};

/// An entity that asks for none of the three.
struct PlainEntity
{};

}  // namespace

TEST(avb_entity_reactor_time, an_entity_with_the_time_point_forms_is_told_time_points)
{
    TypedEntity entity;
    entity_tell_cycle_time(entity, 5 * SECOND, RAW);
    EXPECT_TRUE(entity.calls.now == reactor_time(5 * SECOND));
    EXPECT_TRUE(entity.calls.raw == RAW);
    EXPECT_EQ(entity_poll_timeout_ms(entity, 100, 6 * SECOND), 99);
    EXPECT_TRUE(entity.calls.now == reactor_time(6 * SECOND));
    entity_end_cycle(entity, 7 * SECOND);
    EXPECT_TRUE(entity.calls.now == reactor_time(7 * SECOND));
    EXPECT_EQ(entity.calls.typed, 3);
    EXPECT_EQ(entity.calls.counted, 0);
}

TEST(avb_entity_reactor_time, an_entity_with_the_older_forms_alone_is_told_the_count)
{
    CountedEntity entity;
    entity_tell_cycle_time(entity, 5 * SECOND, RAW);
    EXPECT_EQ(entity.calls.now_ns, 5 * SECOND);
    EXPECT_TRUE(entity.calls.raw == RAW);
    EXPECT_EQ(entity_poll_timeout_ms(entity, 100, 6 * SECOND), 98);
    EXPECT_EQ(entity.calls.now_ns, 6 * SECOND);
    entity_end_cycle(entity, 7 * SECOND);
    EXPECT_EQ(entity.calls.now_ns, 7 * SECOND);
    EXPECT_EQ(entity.calls.typed, 0);
    EXPECT_EQ(entity.calls.counted, 3);
}

TEST(avb_entity_reactor_time, an_entity_with_both_is_told_time_points)
{
    BothEntity entity;
    entity_tell_cycle_time(entity, 5 * SECOND, RAW);
    EXPECT_EQ(entity_poll_timeout_ms(entity, 100, 6 * SECOND), 99);
    entity_end_cycle(entity, 7 * SECOND);
    EXPECT_EQ(entity.calls.typed, 3);
    EXPECT_EQ(entity.calls.counted, 0);
}

TEST(avb_entity_reactor_time, an_entity_that_asks_for_none_is_left_alone)
{
    PlainEntity entity;
    entity_tell_cycle_time(entity, 5 * SECOND, RAW);
    EXPECT_EQ(entity_poll_timeout_ms(entity, 100, 6 * SECOND), 100);
    entity_end_cycle(entity, 7 * SECOND);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_reactor_time_test)
