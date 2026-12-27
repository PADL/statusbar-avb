// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// What an entity does with a model blob whose counts and sizes are outside what a descriptor can
// hold: the blob is a file, and a damaged one is served or refused without reading past anything.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/nanoavb/nanoavb_aem_entity_model.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::nanoavb;
using namespace statusbar::atdecc::aem;

namespace {

/// What READ_DESCRIPTOR serves for descriptor 0 of @p type from a model blob that holds the fixed
/// part of @p desc alone.
template <typename T>
auto served_from_blob(T const& desc, uint16_t const type) -> std::vector<uint8_t>
{
    AemBlobWriter writer;
    writer.add(0, type, 0, make_const_span(desc).first(T::LENGTH));
    auto const blob = writer.write();
    auto const storage = DescriptorStorage::create(std::span<uint8_t const>{blob});
    EXPECT_TRUE(storage.has_value());
    DescriptorStorageHandler handler{*storage};
    std::array<uint8_t, 1472> out{};
    DescriptorRef const ref{.configuration_index = 0, .descriptor_type = type, .descriptor_index = 0};
    size_t const n = AemEntityModel{handler}.get_descriptor_for_wire(ref, out);
    return {out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n)};
}

}  // namespace

// A CLOCK_DOMAIN whose clock_sources_count is more than the descriptor holds is served whole and
// no longer, with the count it is served with.
TEST(aem_model_bounds, a_clock_domain_with_too_many_sources_is_served_cut_to_what_it_holds)
{
    DescriptorClockDomain authored{};
    authored.clock_sources_count = static_cast<uint16_t>(DescriptorClockDomain::MAX_CLOCK_SOURCES + 1);
    auto const wire = served_from_blob(authored, DESCRIPTOR_CLOCK_DOMAIN);
    EXPECT_EQ(wire.size(), sizeof(DescriptorClockDomain));
    DescriptorClockDomain got{};
    span_load_padded(got, std::span<uint8_t const>{wire});
    EXPECT_EQ(got.clock_sources_count.get(), DescriptorClockDomain::MAX_CLOCK_SOURCES);

    authored.clock_sources_count = static_cast<uint16_t>(698);  // 76 + 698 * 2 is the whole response buffer
    EXPECT_EQ(served_from_blob(authored, DESCRIPTOR_CLOCK_DOMAIN).size(), sizeof(DescriptorClockDomain));
}

TEST(aem_model_bounds, a_video_map_with_too_many_mappings_is_served_cut_to_what_it_holds)
{
    DescriptorVideoMap authored{};
    authored.number_of_mappings = static_cast<uint16_t>(DescriptorVideoMap::MAX_MAPPINGS + 1);
    auto const wire = served_from_blob(authored, DESCRIPTOR_VIDEO_MAP);
    EXPECT_EQ(wire.size(), sizeof(DescriptorVideoMap));
    DescriptorVideoMap got{};
    span_load_padded(got, std::span<uint8_t const>{wire});
    EXPECT_EQ(got.number_of_mappings.get(), DescriptorVideoMap::MAX_MAPPINGS);
}

TEST(aem_model_bounds, a_sensor_map_with_too_many_mappings_is_served_cut_to_what_it_holds)
{
    DescriptorSensorMap authored{};
    authored.number_of_mappings = static_cast<uint16_t>(DescriptorSensorMap::MAX_MAPPINGS + 1);
    auto const wire = served_from_blob(authored, DESCRIPTOR_SENSOR_MAP);
    EXPECT_EQ(wire.size(), sizeof(DescriptorSensorMap));
    DescriptorSensorMap got{};
    span_load_padded(got, std::span<uint8_t const>{wire});
    EXPECT_EQ(got.number_of_mappings.get(), DescriptorSensorMap::MAX_MAPPINGS);
}

// The octets of a MATRIX grid are counted in 32 bits and refused when 32 bits cannot hold them: a
// grid of 2^32 + 4096 octets is not kept as one of 4096.
TEST(aem_model_bounds, a_matrix_grid_whose_octets_pass_32_bits_is_not_kept)
{
    constexpr uint32_t MOST = 4096;
    EXPECT_EQ(matrix_grid_octets(16U * 16U, 4, MOST), 1024U);
    EXPECT_EQ(matrix_grid_octets(32U * 32U, 4, MOST), 4096U);
    EXPECT_EQ(matrix_grid_octets(32U * 32U, 8, MOST), 0U);
    EXPECT_EQ(matrix_grid_octets(17408U * 61681U, 4, MOST), 0U);  // 2^32 + 4096 octets
    EXPECT_EQ(matrix_grid_octets(0xFFFFU * 0xFFFFU, 8, MOST), 0U);
    EXPECT_EQ(matrix_grid_octets(0, 4, MOST), 0U);
}

TEST_MAIN(statusbar_nanoavb, nanoavb_aem_model_bounds_test)
