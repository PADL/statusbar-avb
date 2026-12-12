// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/atdecc/atdecc_aem_control_values.hpp"

#include "statusbar/test/test.hpp"

#include <cstring>

using namespace statusbar;
using namespace statusbar::atdecc::aem;

TEST(aem_control_values, unpack_pack_roundtrip)
{
    uint16_t const raw = pack_control_value_type(true, false, CONTROL_LINEAR_UINT16);
    auto const bits = unpack_control_value_type(raw);
    EXPECT_TRUE(bits.read_only);
    EXPECT_FALSE(bits.unknown);
    EXPECT_EQ(bits.value_type, CONTROL_LINEAR_UINT16);

    uint16_t const raw2 = pack_control_value_type(false, true, CONTROL_SMPTE_TIME);
    auto const bits2 = unpack_control_value_type(raw2);
    EXPECT_FALSE(bits2.read_only);
    EXPECT_TRUE(bits2.unknown);
    EXPECT_EQ(bits2.value_type, CONTROL_SMPTE_TIME);

    uint16_t const raw3 = pack_control_value_type(true, true, CONTROL_VENDOR);
    EXPECT_EQ(raw3 & CONTROL_VALUE_TYPE_MASK, CONTROL_VENDOR);
    EXPECT_TRUE((raw3 & CONTROL_VALUE_TYPE_READONLY_FLAG) != 0U);
    EXPECT_TRUE((raw3 & CONTROL_VALUE_TYPE_UNKNOWN_FLAG) != 0U);
}

TEST(aem_control_values, element_size_spec_table)
{
    EXPECT_EQ(control_value_element_size(CONTROL_LINEAR_INT8), 1U);
    EXPECT_EQ(control_value_element_size(CONTROL_LINEAR_UINT16), 2U);
    EXPECT_EQ(control_value_element_size(CONTROL_LINEAR_INT32), 4U);
    EXPECT_EQ(control_value_element_size(CONTROL_LINEAR_DOUBLE), 8U);
    EXPECT_EQ(control_value_element_size(CONTROL_SELECTOR_STRING), 2U);
    EXPECT_EQ(control_value_element_size(CONTROL_ARRAY_FLOAT), 4U);
    EXPECT_EQ(control_value_element_size(CONTROL_SMPTE_TIME), 10U);
    EXPECT_EQ(control_value_element_size(CONTROL_GPTP_TIME), 10U);
    EXPECT_EQ(control_value_element_size(CONTROL_SAMPLE_RATE), 4U);
    EXPECT_EQ(control_value_element_size(CONTROL_BODE_PLOT), 12U);
    EXPECT_EQ(control_value_element_size(CONTROL_UTF8), 0U);
    EXPECT_EQ(control_value_element_size(CONTROL_VENDOR), 0U);
}

TEST(aem_control_values, family_predicates)
{
    EXPECT_TRUE(is_linear_value_type(CONTROL_LINEAR_INT8));
    EXPECT_TRUE(is_linear_value_type(CONTROL_LINEAR_DOUBLE));
    EXPECT_FALSE(is_linear_value_type(CONTROL_SELECTOR_INT8));

    EXPECT_TRUE(is_selector_value_type(CONTROL_SELECTOR_INT8));
    EXPECT_TRUE(is_selector_value_type(CONTROL_SELECTOR_STRING));
    EXPECT_FALSE(is_selector_value_type(CONTROL_ARRAY_INT8));

    EXPECT_TRUE(is_array_value_type(CONTROL_ARRAY_INT8));
    EXPECT_TRUE(is_array_value_type(CONTROL_ARRAY_DOUBLE));
    EXPECT_FALSE(is_array_value_type(CONTROL_UTF8));
}

TEST(aem_control_values, value_type_names)
{
    EXPECT_EQ(control_value_type_name(CONTROL_LINEAR_UINT16), "CONTROL_LINEAR_UINT16");
    EXPECT_EQ(control_value_type_name(CONTROL_UTF8), "CONTROL_UTF8");
    EXPECT_EQ(control_value_type_name(CONTROL_VENDOR), "CONTROL_VENDOR");
    EXPECT_EQ(control_value_type_name(CONTROL_VALUE_TYPE_EXPANSION), "EXPANSION");
    EXPECT_EQ(control_value_type_name(0x1000), "Reserved");
}

TEST(aem_control_values, linear_entry_uint8_accessors)
{
    LinearValueEntry<uint8_t> e{};
    e.set_minimum(0);
    e.set_maximum(255);
    e.set_step(1);
    e.set_default_value(128);
    e.set_current(42);
    e.unit = ControlUnits{0, UNIT_CODE_UNITLESS};

    EXPECT_EQ(e.minimum(), 0U);
    EXPECT_EQ(e.maximum(), 255U);
    EXPECT_EQ(e.step(), 1U);
    EXPECT_EQ(e.default_value(), 128U);
    EXPECT_EQ(e.current(), 42U);
    EXPECT_EQ(e.unit.code.get(), UNIT_CODE_UNITLESS);
}

TEST(aem_control_values, linear_entry_int16_signed_roundtrip)
{
    LinearValueEntry<int16_t> e{};
    e.set_minimum(-32768);
    e.set_maximum(32767);
    e.set_step(10);
    e.set_default_value(0);
    e.set_current(-1234);

    EXPECT_EQ(e.minimum(), -32768);
    EXPECT_EQ(e.maximum(), 32767);
    EXPECT_EQ(e.current(), -1234);
}

TEST(aem_control_values, linear_entry_float_roundtrip)
{
    LinearValueEntry<float> e{};
    e.set_minimum(-1.0F);
    e.set_maximum(1.0F);
    e.set_step(0.1F);
    e.set_default_value(0.0F);
    e.set_current(0.25F);

    EXPECT_TRUE(e.minimum() == -1.0F);
    EXPECT_TRUE(e.maximum() == 1.0F);
    EXPECT_TRUE(e.current() == 0.25F);
}

TEST(aem_control_values, linear_entry_uint64_roundtrip)
{
    LinearValueEntry<uint64_t> e{};
    e.set_minimum(0);
    e.set_maximum(0xFFFFFFFFFFFFFFFFULL);
    e.set_current(0x0123456789ABCDEFULL);

    EXPECT_EQ(e.minimum(), 0ULL);
    EXPECT_EQ(e.maximum(), 0xFFFFFFFFFFFFFFFFULL);
    EXPECT_EQ(e.current(), 0x0123456789ABCDEFULL);
    EXPECT_EQ(sizeof(e), 44U);
}

TEST(aem_control_values, gptp_time_value_seconds_roundtrip)
{
    GptpTimeValue g{};
    g.set_seconds(0x0123456789ABULL);
    g.gptp_nanoseconds = 500'000'000;

    EXPECT_EQ(g.seconds(), 0x0123456789ABULL);
    EXPECT_EQ(g.gptp_nanoseconds.get(), 500'000'000U);
    // Wire bytes are MSB-first
    EXPECT_EQ(g.gptp_seconds.span()[0], 0x01);
    EXPECT_EQ(g.gptp_seconds.span()[5], 0xAB);
}

TEST(aem_control_values, smpte_time_value_sizeof)
{
    EXPECT_EQ(sizeof(SmpteTimeValue), 10U);
}

TEST(aem_control_values, sample_rate_value_sizeof)
{
    EXPECT_EQ(sizeof(SampleRateValue), 16U);
}

TEST(aem_control_values, bode_plot_header_sizeof)
{
    EXPECT_EQ(sizeof(BodePlotHeader), 48U);
    EXPECT_EQ(sizeof(BodePlotPoint), 12U);
}

// IEEE 1722.1-2021 7.3.5.2.1: a linear control's value lies between its minimum and maximum, on its
// step. Milan v1.3 5.3.12's IDENTIFY control (LINEAR_UINT8, 0 / 255 / step 255) takes 0 and 255 alone.
TEST(aem_control_values, a_linear_value_is_within_its_range_and_on_its_step)
{
    using statusbar::atdecc::aem::linear_value_allowed;
    std::array<uint8_t, 3> const identify{0, 255, 255};  // minimum, maximum, step
    auto const u8 = [&identify](uint8_t const v) {
        std::array<uint8_t, 1> const value{v};
        return linear_value_allowed(CONTROL_LINEAR_UINT8, 1, identify, value);
    };
    EXPECT_TRUE(u8(0));
    EXPECT_TRUE(u8(255));
    EXPECT_FALSE(u8(7));
    EXPECT_FALSE(u8(254));

    // A signed 16-bit range of -20..20 in steps of 5.
    std::array<uint8_t, 6> const gain{0xFF, 0xEC, 0x00, 0x14, 0x00, 0x05};
    auto const i16 = [&gain](int16_t const v) {
        std::array<uint8_t, 2> const value{static_cast<uint8_t>(static_cast<uint16_t>(v) >> 8U), static_cast<uint8_t>(v)};
        return linear_value_allowed(CONTROL_LINEAR_INT16, 2, gain, value);
    };
    EXPECT_TRUE(i16(-20));
    EXPECT_TRUE(i16(-5));
    EXPECT_TRUE(i16(0));
    EXPECT_TRUE(i16(20));
    EXPECT_FALSE(i16(-25));  // below the minimum
    EXPECT_FALSE(i16(25));   // above the maximum
    EXPECT_FALSE(i16(3));    // off the step

    // No step: any value in the range. No range (maximum not above minimum): nothing to check against.
    std::array<uint8_t, 12> const level{0, 0, 0, 10, 0, 0, 0, 100, 0, 0, 0, 0};
    std::array<uint8_t, 4> const in{0, 0, 0, 37};
    std::array<uint8_t, 4> const over{0, 0, 0, 101};
    EXPECT_TRUE(linear_value_allowed(CONTROL_LINEAR_UINT32, 4, level, in));
    EXPECT_FALSE(linear_value_allowed(CONTROL_LINEAR_UINT32, 4, level, over));
    std::array<uint8_t, 4> const under{0, 0, 0, 5};
    EXPECT_FALSE(linear_value_allowed(CONTROL_LINEAR_UINT32, 4, level, under));
    std::array<uint8_t, 3> const unranged{0, 0, 0};
    std::array<uint8_t, 1> const any{200};
    EXPECT_TRUE(linear_value_allowed(CONTROL_LINEAR_UINT8, 1, unranged, any));

    // A FLOAT range of -1.0..1.0: its bounds, and just outside.
    std::array<uint8_t, 12> const real{0xBF, 0x80, 0, 0, 0x3F, 0x80, 0, 0, 0, 0, 0, 0};
    std::array<uint8_t, 4> const half{0x3F, 0x00, 0, 0};  // 0.5
    std::array<uint8_t, 4> const two{0x40, 0x00, 0, 0};   // 2.0
    EXPECT_TRUE(linear_value_allowed(CONTROL_LINEAR_FLOAT, 4, real, half));
    EXPECT_FALSE(linear_value_allowed(CONTROL_LINEAR_FLOAT, 4, real, two));
}

TEST_MAIN(statusbar_atdecc, atdecc_aem_control_values_test)

// IEEE 1722.1-2021 7.3.3: a value's units are a code and a power of ten. A linear control's entry
// holds its own after its five numbers; an array's items share one, after the four numbers they share.
TEST(aem_control_values, the_units_of_a_value_are_read_from_where_its_value_type_keeps_them)
{
    using statusbar::atdecc::aem::control_value_units;
    using statusbar::atdecc::aem::control_value_units_offset;

    // Two LINEAR_INT16 entries of 14 octets: the units of the second are at 14 + 10.
    EXPECT_TRUE(control_value_units_offset(CONTROL_LINEAR_INT16, 0) == std::optional<size_t>{10});
    EXPECT_TRUE(control_value_units_offset(CONTROL_LINEAR_INT16, 1) == std::optional<size_t>{24});
    std::array<uint8_t, 28> linear{};
    linear[10] = 0x00;
    linear[11] = UNIT_CODE_PERCENT;
    linear[24] = 0xFF;
    linear[25] = UNIT_CODE_KELVIN;
    auto const percent = std::optional{ControlUnits{0, UNIT_CODE_PERCENT}};
    auto const tenths_of_a_kelvin = std::optional{ControlUnits{-1, UNIT_CODE_KELVIN}};
    EXPECT_TRUE(control_value_units(CONTROL_LINEAR_INT16, linear, 0) == percent);
    EXPECT_TRUE(control_value_units(CONTROL_LINEAR_INT16, linear, 1) == tenths_of_a_kelvin);
    // A third entry the details do not hold.
    EXPECT_FALSE(control_value_units(CONTROL_LINEAR_INT16, linear, 2).has_value());

    // An ARRAY_INT16 of any number of items: one units field, after minimum, maximum, step and default.
    EXPECT_TRUE(control_value_units_offset(CONTROL_ARRAY_INT16, 0) == std::optional<size_t>{8});
    EXPECT_TRUE(control_value_units_offset(CONTROL_ARRAY_INT16, 3) == std::optional<size_t>{8});
    EXPECT_TRUE(control_value_units_offset(CONTROL_ARRAY_FLOAT, 1) == std::optional<size_t>{16});
    std::array<uint8_t, 16> array{};
    array[8] = 0xFF;
    array[9] = UNIT_CODE_KELVIN;
    EXPECT_TRUE(control_value_units(CONTROL_ARRAY_INT16, array, 0) == tenths_of_a_kelvin);
    EXPECT_TRUE(control_value_units(CONTROL_ARRAY_INT16, array, 1) == tenths_of_a_kelvin);
    // Details that end inside the units field, and a value type that has none.
    EXPECT_FALSE(control_value_units(CONTROL_ARRAY_INT16, std::span<uint8_t const>{array}.first(9), 0).has_value());
    EXPECT_FALSE(control_value_units_offset(CONTROL_UTF8, 0).has_value());
    EXPECT_FALSE(control_value_units(CONTROL_UTF8, array, 0).has_value());
}

// The multiplier is a signed power of ten: -1 makes tenths of the numbers on the wire.
TEST(aem_control_values, the_scale_of_units_is_ten_to_their_multiplier)
{
    using statusbar::atdecc::aem::units_scale;
    auto const scale = [](int8_t const multiplier) { return units_scale(ControlUnits{multiplier, UNIT_CODE_PERCENT}); };
    EXPECT_EQ(scale(0), 1.0);
    EXPECT_EQ(scale(-1), 0.1);
    EXPECT_EQ(scale(-2), 0.01);
    EXPECT_EQ(scale(3), 1000.0);
}
