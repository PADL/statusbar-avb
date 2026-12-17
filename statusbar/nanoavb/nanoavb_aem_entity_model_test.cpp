// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for AemEntityHandler + AemEntityModel (Phase 3 refactor).
// Exercises the handler-backed dispatch path: a trivial handler that
// implements only a few descriptor types, and verifies that the model
// routes READ_DESCRIPTOR / GET_NAME / SET_NAME correctly.

#include "statusbar/nanoavb/nanoavb_aem_entity_model.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avtp/avtp_stream_format.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/nanoavb/nanoavb_aem_entity_handler.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::nanoavb;
using statusbar::atdecc::AEM_STATUS_BAD_ARGUMENTS;
using statusbar::atdecc::AEM_STATUS_NOT_IMPLEMENTED;
using statusbar::atdecc::AEM_STATUS_SUCCESS;
using statusbar::atdecc::MAX_AEM_DESCRIPTOR_SIZE;
using statusbar::atdecc::aem::DESCRIPTOR_AUDIO_MAP;
using statusbar::atdecc::aem::DESCRIPTOR_CONFIGURATION;
using statusbar::atdecc::aem::DESCRIPTOR_ENTITY;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_OUTPUT;
using statusbar::atdecc::aem::DescriptorAudioMap;
using statusbar::atdecc::aem::DescriptorConfiguration;
using statusbar::atdecc::aem::DescriptorEntity;
using statusbar::atdecc::aem::DescriptorRef;
using statusbar::atdecc::aem::DescriptorStream;
using statusbar::atdecc::aem::NameRef;

namespace {

/// A minimal test handler that implements a handful of descriptor
/// types and records some state so the tests can observe it.
class TestHandler : public AemEntityHandler
{
  public:
    auto on_get_entity(DescriptorId /*id*/, DescriptorEntity& desc) -> bool override
    {
        desc.entity_name = AtdeccString{"TestEntity"};
        desc.configurations_count = 1;
        desc.current_configuration = 0;
        return true;
    }

    auto on_get_configuration(DescriptorId id, DescriptorConfiguration& desc) -> bool override
    {
        if (id.ref.descriptor_index != 0) {
            return false;
        }
        desc.object_name = AtdeccString{"Config0"};
        desc.descriptor_counts_count = 2;
        desc.descriptor_counts[0].descriptor_type = DESCRIPTOR_STREAM_INPUT;
        desc.descriptor_counts[0].count = 1;
        desc.descriptor_counts[1].descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
        desc.descriptor_counts[1].count = 1;
        return true;
    }

    auto on_get_stream(DescriptorId id, DescriptorStream& desc) -> bool override
    {
        // Distinguish direction by id.ref.descriptor_type, same handler method.
        if (id.ref.descriptor_index != 0) {
            return false;
        }
        if (id.ref.descriptor_type == DESCRIPTOR_STREAM_INPUT) {
            desc.object_name = AtdeccString{"StreamIn0"};
        } else if (id.ref.descriptor_type == DESCRIPTOR_STREAM_OUTPUT) {
            desc.object_name = AtdeccString{"StreamOut0"};
        } else {
            return false;
        }
        desc.number_of_formats = 1;
        desc.stream_formats[0] = ieee::Eui64{0x00, 0xA0, 0x20, 0x41, 0x00, 0x00, 0x00, 0x00};
        return true;
    }

    auto on_get_audio_map(DescriptorId id, DescriptorAudioMap& desc) -> bool override
    {
        if (id.ref.descriptor_index != 0) {
            return false;
        }
        desc.number_of_mappings = 2;
        desc.mappings[0].mapping_stream_channel = 0;
        desc.mappings[0].mapping_cluster_channel = 1;
        desc.mappings[1].mapping_stream_channel = 1;
        desc.mappings[1].mapping_cluster_channel = 2;
        return true;
    }

    // GET_NAME: entity_name at name_index 0, group_name at name_index 1.
    auto on_get_name(DescriptorId id, uint16_t const name_index) const -> std::optional<AtdeccString> override
    {
        if ((id.ref.descriptor_type == DESCRIPTOR_ENTITY) && (id.ref.descriptor_index == 0)) {
            if (name_index == 0) {
                return AtdeccString{"TestEntity"};
            }
            if (name_index == 1) {
                return set_group_name_;  // initially empty
            }
        }
        return std::nullopt;
    }

    auto on_set_name(DescriptorId id, uint16_t const name_index, AtdeccString const& name) -> uint8_t override
    {
        if ((id.ref.descriptor_type == DESCRIPTOR_ENTITY) && (id.ref.descriptor_index == 0) && (name_index == 1)) {
            set_group_name_ = name;
            return AEM_STATUS_SUCCESS;
        }
        return AEM_STATUS_NOT_IMPLEMENTED;
    }

    AtdeccString set_group_name_{};
};

}  // namespace

// ===========================================================================
// AemEntityModel dispatch tests
// ===========================================================================

TEST(aem_model_dispatch, unsupported_descriptor_type_returns_zero)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};

    // No VIDEO_UNIT in the test handler — should return 0.
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = 0x0003 /*VIDEO_UNIT*/, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, static_cast<size_t>(0));
}

TEST(aem_model_dispatch, out_of_range_descriptor_type_returns_zero)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};

    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = 0xFFFF, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, static_cast<size_t>(0));
}

TEST(aem_model_dispatch, entity_descriptor_round_trips)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};

    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, DescriptorEntity::wire_size());

    // The written bytes should deserialize back to an equivalent struct.
    DescriptorEntity parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.configurations_count.get(), static_cast<uint16_t>(1));
    EXPECT_EQ(parsed.current_configuration.get(), static_cast<uint16_t>(0));
    EXPECT_EQ(parsed.descriptor_type.get(), DESCRIPTOR_ENTITY);
}

TEST(aem_model_dispatch, configuration_round_trips_with_inline_trailer)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};

    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_CONFIGURATION, .descriptor_index = 0},
        make_span(buf));
    EXPECT_EQ(n, DescriptorConfiguration::LENGTH + (2 * sizeof(statusbar::atdecc::aem::DescriptorCountEntry)));

    // Deserialize and verify the trailer made it onto the wire.
    DescriptorConfiguration parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.descriptor_counts_count.get(), static_cast<uint16_t>(2));
    EXPECT_EQ(parsed.descriptor_counts[0].descriptor_type.get(), DESCRIPTOR_STREAM_INPUT);
    EXPECT_EQ(parsed.descriptor_counts[0].count.get(), static_cast<uint16_t>(1));
    EXPECT_EQ(parsed.descriptor_counts[1].descriptor_type.get(), DESCRIPTOR_STREAM_OUTPUT);
    EXPECT_EQ(parsed.descriptor_counts[1].count.get(), static_cast<uint16_t>(1));
}

TEST(aem_model_dispatch, stream_input_and_output_share_handler_method)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf_in{};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf_out{};

    auto const n_in = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = 0},
        make_span(buf_in));
    auto const n_out = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = 0},
        make_span(buf_out));

    EXPECT_EQ(n_in, n_out);
    EXPECT_EQ(n_in, DescriptorStream::LENGTH + sizeof(ieee::Eui64));

    // The descriptor_type field in the serialized bytes should reflect
    // the requested variant, proving the dispatch wrapper set it from ref.
    DescriptorStream in_parsed{};
    span_load_padded(in_parsed, std::span<uint8_t const>{buf_in.data(), n_in});
    EXPECT_EQ(in_parsed.descriptor_type.get(), DESCRIPTOR_STREAM_INPUT);
    EXPECT_EQ(in_parsed.number_of_formats.get(), static_cast<uint16_t>(1));

    DescriptorStream out_parsed{};
    span_load_padded(out_parsed, std::span<uint8_t const>{buf_out.data(), n_out});
    EXPECT_EQ(out_parsed.descriptor_type.get(), DESCRIPTOR_STREAM_OUTPUT);
}

// IEEE 1722.1-2021 Table 7-8: a served STREAM descriptor's redundant_offset is 138 + 8*N, the end of its formats,
// whatever the handler left there (this one leaves 0, as a model compiled before did). A controller that takes the
// offset as the end of the formats list reads exactly the formats.
TEST(aem_model_dispatch, a_stream_descriptor_is_served_with_its_redundant_offset_at_the_end_of_its_formats)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = 0},
        make_span(buf));
    EXPECT_EQ(n, DescriptorStream::LENGTH + sizeof(ieee::Eui64));
    auto const doublet = [&buf](size_t const at) { return static_cast<uint16_t>((buf.at(at) << 8U) | buf.at(at + 1)); };
    uint16_t const formats_offset = doublet(82);
    uint16_t const formats = doublet(84);
    uint16_t const redundant_offset = doublet(132);
    EXPECT_EQ(formats_offset, 138U);
    EXPECT_EQ(redundant_offset, formats_offset + (8U * formats));
    EXPECT_EQ(redundant_offset, n);  // no redundant streams: the descriptor ends there
    EXPECT_EQ(doublet(134), 0U);
}

TEST(aem_model_dispatch, variable_trailer_audio_map)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};

    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_AUDIO_MAP, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, DescriptorAudioMap::LENGTH + (2 * sizeof(statusbar::atdecc::aem::AudioMapping)));

    DescriptorAudioMap parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.number_of_mappings.get(), static_cast<uint16_t>(2));
    EXPECT_EQ(parsed.mappings[0].mapping_cluster_channel.get(), static_cast<uint16_t>(1));
    EXPECT_EQ(parsed.mappings[1].mapping_cluster_channel.get(), static_cast<uint16_t>(2));
}

TEST(aem_model_dispatch, small_output_buffer_returns_zero)
{
    TestHandler handler;
    AemEntityModel model{handler};
    // 10 bytes is too small for even the 74-byte CONFIGURATION wire size.
    std::array<uint8_t, 10> buf{};

    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_CONFIGURATION, .descriptor_index = 0},
        make_span(buf));
    EXPECT_EQ(n, static_cast<size_t>(0));
}

// ===========================================================================
// GET_NAME / SET_NAME
// ===========================================================================

TEST(aem_model_names, get_name_missing_returns_zero)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, 72> buf{};

    // name_index 5 is not handled.
    NameRef const ref{
        .descriptor = {.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, .name_index = 5};
    auto const n = model.get_name_for_wire(ref, make_span(buf));
    EXPECT_EQ(n, static_cast<size_t>(0));
}

TEST(aem_model_names, get_name_entity_name_round_trips)
{
    TestHandler handler;
    AemEntityModel model{handler};
    std::array<uint8_t, 72> buf{};

    NameRef const ref{
        .descriptor = {.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, .name_index = 0};
    auto const n = model.get_name_for_wire(ref, make_span(buf));
    EXPECT_EQ(n, static_cast<size_t>(72));

    // Parse the response header via the wire struct.
    atdecc::aem::AemNameCommandPayload parsed{};
    span_load(parsed, std::span<uint8_t const>{buf});
    EXPECT_EQ(parsed.descriptor_type.get(), DESCRIPTOR_ENTITY);
    EXPECT_EQ(parsed.descriptor_index.get(), static_cast<uint16_t>(0));
    EXPECT_EQ(parsed.name_index.get(), static_cast<uint16_t>(0));

    // Parse the 64-byte name bytes as a string_view via the project helper
    // (avoids a raw reinterpret_cast) and compare the "TestEntity" prefix.
    auto const name_view = statusbar::as_string_view(make_const_span(buf, {.start = 8, .length = 10}));
    EXPECT_EQ(std::string{name_view}, std::string{"TestEntity"});
}

TEST(aem_model_names, set_name_persists_and_round_trips_through_get)
{
    TestHandler handler;
    AemEntityModel model{handler};

    // Build a SET_NAME command body: header (8 bytes) + AtdeccString (64 bytes).
    std::array<uint8_t, 72> cmd{};
    // descriptor_type = ENTITY (0x0000), index 0, name_index 1 (group_name), config 0.
    cmd[0] = 0x00;
    cmd[1] = 0x00;  // descriptor_type = 0x0000
    cmd[2] = 0x00;
    cmd[3] = 0x00;  // descriptor_index = 0
    cmd[4] = 0x00;
    cmd[5] = 0x01;  // name_index = 1
    cmd[6] = 0x00;
    cmd[7] = 0x00;  // configuration_index = 0
    std::string_view const new_name = "HelloGroup";
    span_copy(make_span(cmd, {.start = 8}), make_const_span(new_name));

    auto const status = model.apply_set_name(std::span<uint8_t const>{cmd});
    EXPECT_EQ(status, AEM_STATUS_SUCCESS);

    // Now GET_NAME for the same NameRef and verify the new value round-trips.
    std::array<uint8_t, 72> resp{};
    NameRef const ref{
        .descriptor = {.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, .name_index = 1};
    auto const n = model.get_name_for_wire(ref, make_span(resp));
    EXPECT_EQ(n, static_cast<size_t>(72));

    auto const parsed_view = statusbar::as_string_view(make_const_span(resp, {.start = 8, .length = new_name.size()}));
    EXPECT_EQ(std::string{parsed_view}, std::string{new_name});
}

TEST(aem_model_names, set_name_undersized_body_returns_bad_arguments)
{
    TestHandler handler;
    AemEntityModel model{handler};

    std::array<uint8_t, 10> short_cmd{};
    auto const status = model.apply_set_name(std::span<uint8_t const>{short_cmd});
    EXPECT_EQ(status, AEM_STATUS_BAD_ARGUMENTS);
}

TEST(aem_model_names, set_name_to_unknown_field_reports_not_implemented)
{
    TestHandler handler;
    AemEntityModel model{handler};

    // Build a SET_NAME for a name the handler doesn't support
    // (descriptor_type CONFIGURATION, name_index 3).
    std::array<uint8_t, 72> cmd{};
    cmd[1] = DESCRIPTOR_CONFIGURATION;  // 0x0001 in little-endian-of-the-high-byte
    cmd[5] = 0x03;                      // name_index = 3
    auto const status = model.apply_set_name(std::span<uint8_t const>{cmd});
    EXPECT_EQ(status, AEM_STATUS_NOT_IMPLEMENTED);
}

// ===========================================================================
// DescriptorStorageHandler — the reusable "serve everything from a blob"
// handler. Tests build a tiny in-memory .aem blob with exactly one ENTITY
// descriptor and verify that the handler approves lookups for what's there
// and rejects lookups for what isn't.
// ===========================================================================

namespace {

/// Build a minimal .aem blob containing one ENTITY descriptor (312 bytes)
/// with a distinctive entity_name, plus one symbol (42) for that descriptor.
/// Author the .aem container scaffolding for a single-descriptor test blob
/// (header + one TOC entry, no symbols) via the DescriptorStorage wire
/// structs. The blob is laid out header(20) + TOC(12) + descriptor.
void store_single_descriptor_container(
    std::span<uint8_t> blob, uint16_t const descriptor_type, uint16_t const length, uint32_t const desc_offset)
{
    using atdecc::aem::DescriptorStorage;
    using atdecc::aem::DescriptorStorageHeader;
    using atdecc::aem::DescriptorStorageTocEntry;

    constexpr uint32_t toc_offset = DescriptorStorageHeader::LENGTH;
    DescriptorStorageHeader const header{
        .magic = DescriptorStorage::MAGIC,
        .toc_count = 1,
        .toc_offset = toc_offset,
        .symbol_count = 0,
        .symbol_offset = desc_offset};
    span_store(blob, header);

    DescriptorStorageTocEntry const toc{
        .descriptor_type = descriptor_type,
        .descriptor_index = 0,
        .configuration_index = 0,
        .length = length,
        .offset = desc_offset};
    span_store(blob.subspan(toc_offset), toc);
}

auto make_blob_with_entity(std::string_view entity_name = "BlobEntity") -> std::vector<uint8_t>
{
    using atdecc::aem::AtdeccString;
    using atdecc::aem::DESCRIPTOR_ENTITY;
    using atdecc::aem::DescriptorEntity;
    using atdecc::aem::DescriptorStorage;
    using atdecc::aem::DescriptorStorageHeader;
    using atdecc::aem::DescriptorStorageSymbolEntry;
    using atdecc::aem::DescriptorStorageTocEntry;

    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr uint32_t symbol_entry_size = 10;
    constexpr uint32_t desc_size = DescriptorEntity::LENGTH;  // 312

    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t symbol_offset = toc_offset + toc_entry_size;
    constexpr uint32_t desc_offset = symbol_offset + symbol_entry_size;
    constexpr uint32_t total = desc_offset + desc_size;

    std::vector<uint8_t> blob(total, 0);

    DescriptorStorageHeader const header{
        .magic = DescriptorStorage::MAGIC,
        .toc_count = 1,
        .toc_offset = toc_offset,
        .symbol_count = 1,
        .symbol_offset = symbol_offset};
    span_store(make_span(blob), header);

    DescriptorStorageTocEntry const toc{
        .descriptor_type = DESCRIPTOR_ENTITY,
        .descriptor_index = 0,
        .configuration_index = 0,
        .length = desc_size,
        .offset = desc_offset};
    span_store(make_span(blob, {.start = toc_offset}), toc);

    DescriptorStorageSymbolEntry const sym{
        .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0, .configuration_index = 0, .symbol = 42};
    span_store(make_span(blob, {.start = symbol_offset}), sym);

    // Write a real DescriptorEntity into the descriptor slot so the
    // struct round-trips through span_load_padded.
    DescriptorEntity desc{};
    desc.entity_name = AtdeccString{entity_name};
    desc.configurations_count = 1;
    span_store(make_span(blob, {.start = desc_offset}), desc);

    return blob;
}

}  // namespace

TEST(descriptor_storage_handler, matrix_signal_serves_blob_trailer)
{
    // MATRIX_SIGNAL's signals trailer is not modeled inline in the wire
    // struct, so the dispatch must append the blob's authored trailer
    // bytes verbatim instead of truncating at the 8-byte fixed part.
    using atdecc::aem::DESCRIPTOR_MATRIX_SIGNAL;
    using atdecc::aem::DescriptorMatrixSignal;
    using atdecc::aem::DescriptorStorageHeader;
    using atdecc::aem::DescriptorStorageTocEntry;

    constexpr uint32_t desc_offset = DescriptorStorageHeader::LENGTH + DescriptorStorageTocEntry::LENGTH;
    constexpr uint16_t desc_len = DescriptorMatrixSignal::LENGTH + 6;  // one 6-byte SignalSource
    std::vector<uint8_t> blob(desc_offset + desc_len, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_MATRIX_SIGNAL, desc_len, desc_offset);

    DescriptorMatrixSignal desc{};
    desc.signals_offset = 8;
    desc.signals_count = 1;
    span_store(make_span(blob, {.start = desc_offset}), desc);
    // The trailer: signal_type=0x1234, signal_index=5, signal_output=6.
    std::array<uint8_t, 6> const trailer{0x12, 0x34, 0x00, 0x05, 0x00, 0x06};
    std::copy(trailer.begin(), trailer.end(), blob.begin() + desc_offset + DescriptorMatrixSignal::LENGTH);

    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemEntityModel model{handler, *storage_result};

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_MATRIX_SIGNAL, .descriptor_index = 0},
        make_span(buf));
    EXPECT_EQ(n, size_t(desc_len));
    EXPECT_TRUE(std::equal(trailer.begin(), trailer.end(), buf.begin() + DescriptorMatrixSignal::LENGTH));

    // The handler-only construction — the command handler's live
    // READ_DESCRIPTOR path — must self-wire to the handler's backing
    // storage and serve the identical full descriptor.
    AemEntityModel handler_only{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf2{};
    auto const n2 = handler_only.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_MATRIX_SIGNAL, .descriptor_index = 0},
        make_span(buf2));
    EXPECT_EQ(n2, size_t(desc_len));
    EXPECT_TRUE(std::equal(buf.begin(), buf.begin() + long(n), buf2.begin()));
}

TEST(descriptor_storage_handler, signal_selector_serves_blob_trailer)
{
    // SIGNAL_SELECTOR's sources list is a trailer wire_size() does not
    // model inline — READ_DESCRIPTOR must serve the authored source list
    // verbatim, with the fixed head still carrying the handler's runtime
    // current_signal.
    using atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR;
    using atdecc::aem::DescriptorSignalSelector;
    using atdecc::aem::DescriptorStorageHeader;
    using atdecc::aem::DescriptorStorageTocEntry;

    constexpr uint32_t desc_offset = DescriptorStorageHeader::LENGTH + DescriptorStorageTocEntry::LENGTH;
    constexpr uint16_t desc_len = DescriptorSignalSelector::LENGTH + 12;  // two 6-byte sources
    std::vector<uint8_t> blob(desc_offset + desc_len, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_SIGNAL_SELECTOR, desc_len, desc_offset);

    DescriptorSignalSelector desc{};
    desc.sources_offset = DescriptorSignalSelector::LENGTH;
    desc.number_of_sources = 2;
    span_store(make_span(blob, {.start = desc_offset}), desc);
    // Two authored sources: {0xffff, 0, 0} and {0xffff, 4, 0}.
    std::array<uint8_t, 12> const trailer{0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x04, 0x00, 0x00};
    std::copy(trailer.begin(), trailer.end(), blob.begin() + desc_offset + DescriptorSignalSelector::LENGTH);

    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemEntityModel model{handler, *storage_result};

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR, .descriptor_index = 0},
        make_span(buf));
    EXPECT_EQ(n, size_t(desc_len));
    EXPECT_TRUE(std::equal(trailer.begin(), trailer.end(), buf.begin() + DescriptorSignalSelector::LENGTH));

    // A runtime selection (validated against the authored list) must show
    // in the served head while the trailer stays authored.
    std::array<uint8_t, 6> const select_second{0xFF, 0xFF, 0x00, 0x04, 0x00, 0x00};
    EXPECT_EQ(
        handler.on_set_descriptor_value(
            atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR,
            DescriptorId{
                .ref =
                    DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR, .descriptor_index = 0},
                .symbol = 0},
            select_second),
        atdecc::AEM_STATUS_SUCCESS);
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf2{};
    auto const n2 = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR, .descriptor_index = 0},
        make_span(buf2));
    EXPECT_EQ(n2, size_t(desc_len));
    atdecc::aem::SignalSource current{};
    span_load(current, std::span<uint8_t const>(buf2).subspan(84, 6));  // current_signal offset
    EXPECT_EQ(current.signal_index.get(), 4);
    EXPECT_TRUE(std::equal(trailer.begin(), trailer.end(), buf2.begin() + DescriptorSignalSelector::LENGTH));
}

TEST(descriptor_storage_handler, timing_serves_its_ptp_instances)
{
    // TIMING's ptp_instances (IEEE 1722.1-2021 Clause 7.2.34) follow its fixed
    // part: READ_DESCRIPTOR must serve number_of_ptp_instances indexes, or a
    // controller reads past the end of the response.
    using atdecc::aem::DESCRIPTOR_TIMING;
    using atdecc::aem::DescriptorStorageHeader;
    using atdecc::aem::DescriptorStorageTocEntry;
    using atdecc::aem::DescriptorTiming;

    constexpr uint32_t desc_offset = DescriptorStorageHeader::LENGTH + DescriptorStorageTocEntry::LENGTH;
    constexpr uint16_t desc_len = DescriptorTiming::LENGTH + 4;  // two PTP_INSTANCE indexes
    std::vector<uint8_t> blob(desc_offset + desc_len, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_TIMING, desc_len, desc_offset);

    DescriptorTiming desc{};
    desc.ptp_instances_offset = DescriptorTiming::LENGTH;
    desc.number_of_ptp_instances = 2;
    span_store(make_span(blob, {.start = desc_offset}), desc);
    std::array<uint8_t, 4> const trailer{0x00, 0x00, 0x00, 0x01};  // PTP_INSTANCE 0 and 1
    std::copy(trailer.begin(), trailer.end(), blob.begin() + desc_offset + DescriptorTiming::LENGTH);

    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemEntityModel handler_only{handler};  // the command handler's READ_DESCRIPTOR path

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = handler_only.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_TIMING, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, size_t(desc_len));
    EXPECT_TRUE(std::equal(trailer.begin(), trailer.end(), buf.begin() + DescriptorTiming::LENGTH));
}

TEST(descriptor_storage_handler, approves_descriptor_that_exists_in_storage)
{
    auto blob = make_blob_with_entity("StorageTest");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler handler{*storage_result};
    AemEntityModel model{handler, *storage_result};

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, DescriptorEntity::wire_size());

    // Round-trip: the preloaded struct should carry the entity_name we wrote.
    DescriptorEntity parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.configurations_count.get(), static_cast<uint16_t>(1));
    auto const name_view = parsed.entity_name.as_string_view();
    // as_string_view trims trailing NULs so the length equals "StorageTest".
    EXPECT_EQ(std::string{name_view}, std::string{"StorageTest"});
}

TEST(descriptor_storage_handler, exposes_backing_storage_for_symbol_resolution)
{
    auto blob = make_blob_with_entity("StorageTest");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler handler{*storage_result};
    // The handler now exposes its blob so the dispatch can resolve symbols.
    AemEntityHandler& base = handler;
    EXPECT_NE(base.descriptor_storage(), nullptr);
    auto sym = base.descriptor_storage()->get_symbol(0, DESCRIPTOR_ENTITY, 0);
    EXPECT_TRUE(sym.has_value());
    EXPECT_EQ(*sym, 42u);
}

namespace {
/// Records the symbol the dispatch passes to on_get_entity, then defers to the
/// storage-backed base. Used to prove the symbol resolves through the HANDLER's
/// storage even when the AemEntityModel itself was built handler-only.
class SymbolRecordingHandler : public DescriptorStorageHandler
{
  public:
    using DescriptorStorageHandler::DescriptorStorageHandler;
    auto on_get_entity(DescriptorId id, DescriptorEntity& desc) -> bool override
    {
        last_entity_symbol = id.symbol;
        return DescriptorStorageHandler::on_get_entity(id, desc);
    }
    uint32_t last_entity_symbol{0xFFFFFFFF};
};
}  // namespace

TEST(descriptor_storage_handler, symbol_resolves_via_handler_storage_when_model_built_handler_only)
{
    // This is the Stage-2 behavior: the command path builds AemEntityModel{handler}
    // WITHOUT explicit storage; symbol_for must fall back to the handler's storage so
    // on_get_* still receives the designer-assigned symbol (42 for the ENTITY here).
    auto blob = make_blob_with_entity("SymTest");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    SymbolRecordingHandler handler{*storage_result};
    AemEntityModel model{handler};  // handler-only -- no explicit storage attached

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, DescriptorEntity::wire_size());
    EXPECT_EQ(handler.last_entity_symbol, 42u);  // resolved from the handler's blob
}

TEST(descriptor_storage_handler, rejects_descriptor_not_in_storage)
{
    auto blob = make_blob_with_entity();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler handler{*storage_result};
    AemEntityModel model{handler, *storage_result};

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};

    // Wrong descriptor_type: the blob only has an ENTITY.
    auto const n_conf = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_CONFIGURATION, .descriptor_index = 0},
        make_span(buf));
    EXPECT_EQ(n_conf, static_cast<size_t>(0));

    // Wrong index.
    auto const n_idx = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 1}, make_span(buf));
    EXPECT_EQ(n_idx, static_cast<size_t>(0));
}

namespace {

/// Derived handler that uses the storage preload but patches the
/// entity_id at runtime — the canonical pattern for applications that
/// load most descriptor fields from a .aem blob and inject a few
/// runtime-dependent fields.
class PatchingHandler : public DescriptorStorageHandler
{
  public:
    PatchingHandler(DescriptorStorage storage, ieee::Eui64 eid)
        : DescriptorStorageHandler{storage}
        , entity_id_{eid}
    {}

    auto on_get_entity(DescriptorId id, DescriptorEntity& desc) -> bool override
    {
        if (!DescriptorStorageHandler::on_get_entity(id, desc)) {
            return false;
        }
        desc.entity_id = entity_id_;
        return true;
    }

  private:
    ieee::Eui64 entity_id_;
};

}  // namespace

TEST(descriptor_storage_handler, derived_handler_patches_runtime_fields)
{
    auto blob = make_blob_with_entity();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    ieee::Eui64 const runtime_eid{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    PatchingHandler handler{*storage_result, runtime_eid};
    AemEntityModel model{handler, *storage_result};

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, make_span(buf));
    EXPECT_EQ(n, DescriptorEntity::wire_size());

    DescriptorEntity parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    // The runtime-patched entity_id should be on the wire, not whatever
    // was in the blob (which defaulted to zero).
    EXPECT_TRUE(parsed.entity_id == runtime_eid);
    // The storage-loaded configurations_count should still be present.
    EXPECT_EQ(parsed.configurations_count.get(), static_cast<uint16_t>(1));
}

// ===========================================================================
// AemCommandHandler(AemEntityHandler&) new-world constructor end-to-end.
// Exercises the handler-based constructor through a full READ_DESCRIPTOR
// AEM command dispatch — no legacy EntityModel involved.
// ===========================================================================

// Milan v1.3 5.4.2.4, READ_DESCRIPTOR: as IEEE 1722.1-2021 7.4.5.
TEST(aem_command_handler_new_ctor, read_descriptor_flows_through_handler)
{
    auto blob = make_blob_with_entity("NewCtorEntity");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    // Construct an AemCommandHandler from a user-supplied AemEntityHandler.
    // No EntityModel anywhere in this code path.
    DescriptorStorageHandler storage_handler{*storage_result};
    AemCommandHandler aem_handler{storage_handler};

    // Build a READ_DESCRIPTOR command header (parsed by process_packet in
    // production; here we call handle_command directly via make_test_result-
    // style wiring by constructing an AemDu and command body by hand).
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, atdecc::AemDu::AEM_DATA_LENGTH + 8);

    // Command body: config_index (2) + reserved (2) + descriptor_type (2) + descriptor_index (2)
    std::array<uint8_t, 8> command_data{};
    // descriptor_type = ENTITY (0x0000) at bytes 4..5 — already zero.
    // descriptor_index = 0 at bytes 6..7 — already zero.

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE + 16> out{};
    auto const response = aem_handler.handle_command(header, command_data, make_span(out));
    EXPECT_EQ(response.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response.size, AemReadDescriptorResponsePayload::LENGTH + DescriptorEntity::wire_size());

    // The response body starts with the 4-byte READ_DESCRIPTOR header
    // (configuration_index + reserved) followed by the ENTITY descriptor wire
    // bytes (which begin with the descriptor's own descriptor_type +
    // descriptor_index). Parse the descriptor back out and verify it's the one
    // we put in the blob.
    DescriptorEntity parsed{};
    span_load_padded(
        parsed, std::span<uint8_t const>{out.data() + AemReadDescriptorResponsePayload::LENGTH, DescriptorEntity::wire_size()});
    auto const name_view = parsed.entity_name.as_string_view();
    EXPECT_EQ(std::string{name_view}, std::string{"NewCtorEntity"});
    EXPECT_EQ(parsed.configurations_count.get(), static_cast<uint16_t>(1));
}

// Milan v1.3 5.4.2.4, READ_DESCRIPTOR: as IEEE 1722.1-2021 7.4.5.
TEST(aem_command_handler_new_ctor, read_descriptor_unknown_returns_no_such_descriptor)
{
    auto blob = make_blob_with_entity();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler storage_handler{*storage_result};
    AemCommandHandler aem_handler{storage_handler};

    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, atdecc::AemDu::AEM_DATA_LENGTH + 8);

    // Request a CONFIGURATION descriptor — the blob only has an ENTITY,
    // so this should be rejected as NO_SUCH_DESCRIPTOR.
    std::array<uint8_t, 8> command_data{};
    command_data[5] = 0x01;  // descriptor_type = CONFIGURATION (0x0001)

    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE + 16> out{};
    auto const response = aem_handler.handle_command(header, command_data, make_span(out));
    EXPECT_EQ(response.status, AEM_STATUS_NO_SUCH_DESCRIPTOR);
}

// ===========================================================================
// DescriptorStorageHandler -- comprehensive on_get_* method tests
// ===========================================================================

namespace {

struct TocInput
{
    uint16_t descriptor_type;
    uint16_t descriptor_index;
    uint16_t configuration_index;
    uint16_t length;
};

auto make_single_descriptor_blob(TocInput entry) -> std::vector<uint8_t>
{
    using atdecc::aem::DescriptorStorage;
    using atdecc::aem::DescriptorStorageHeader;
    using atdecc::aem::DescriptorStorageTocEntry;

    constexpr uint32_t hdr = 20;
    constexpr uint32_t toc = 12;
    uint32_t const desc_off = hdr + toc;
    uint32_t const total = desc_off + entry.length;
    std::vector<uint8_t> b(total, 0);

    DescriptorStorageHeader const header{
        .magic = DescriptorStorage::MAGIC, .toc_count = 1, .toc_offset = hdr, .symbol_count = 0, .symbol_offset = desc_off};
    span_store(make_span(b), header);

    DescriptorStorageTocEntry const toc_entry{
        .descriptor_type = entry.descriptor_type,
        .descriptor_index = entry.descriptor_index,
        .configuration_index = entry.configuration_index,
        .length = entry.length,
        .offset = desc_off};
    span_store(make_span(b, {.start = hdr}), toc_entry);
    return b;
}

template <typename DescT>
void verify_sh(uint16_t dtype, uint16_t dlen, bool (AemEntityHandler::*method)(DescriptorId, DescT&))
{
    auto blob =
        make_single_descriptor_blob({.descriptor_type = dtype, .descriptor_index = 0, .configuration_index = 0, .length = dlen});
    auto sr = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(sr.has_value());
    DescriptorStorageHandler handler{*sr};
    DescriptorId const id_ok{.ref = {.configuration_index = 0, .descriptor_type = dtype, .descriptor_index = 0}, .symbol = 0};
    DescT desc{};
    EXPECT_TRUE((handler.*method)(id_ok, desc));
    DescriptorId const id_bad{.ref = {.configuration_index = 0, .descriptor_type = dtype, .descriptor_index = 99}, .symbol = 0};
    DescT desc2{};
    EXPECT_FALSE((handler.*method)(id_bad, desc2));
}

}  // namespace

TEST(storage_handler_all, on_get_audio_unit)
{
    verify_sh<atdecc::aem::DescriptorAudioUnit>(
        atdecc::aem::DESCRIPTOR_AUDIO_UNIT, atdecc::aem::DescriptorAudioUnit::LENGTH, &AemEntityHandler::on_get_audio_unit);
}
TEST(storage_handler_all, on_get_video_unit)
{
    verify_sh<atdecc::aem::DescriptorVideoUnit>(
        atdecc::aem::DESCRIPTOR_VIDEO_UNIT, atdecc::aem::DescriptorVideoUnit::LENGTH, &AemEntityHandler::on_get_video_unit);
}
TEST(storage_handler_all, on_get_sensor_unit)
{
    verify_sh<atdecc::aem::DescriptorSensorUnit>(
        atdecc::aem::DESCRIPTOR_SENSOR_UNIT, atdecc::aem::DescriptorSensorUnit::LENGTH, &AemEntityHandler::on_get_sensor_unit);
}
TEST(storage_handler_all, on_get_stream)
{
    verify_sh<DescriptorStream>(DESCRIPTOR_STREAM_INPUT, DescriptorStream::MINIMUM_LENGTH, &AemEntityHandler::on_get_stream);
}
TEST(storage_handler_all, on_get_jack)
{
    verify_sh<atdecc::aem::DescriptorJack>(
        atdecc::aem::DESCRIPTOR_JACK_INPUT, atdecc::aem::DescriptorJack::LENGTH, &AemEntityHandler::on_get_jack);
}
TEST(storage_handler_all, on_get_avb_interface)
{
    verify_sh<atdecc::aem::DescriptorAvbInterface>(
        atdecc::aem::DESCRIPTOR_AVB_INTERFACE,
        atdecc::aem::DescriptorAvbInterface::MINIMUM_LENGTH,
        &AemEntityHandler::on_get_avb_interface);
}
TEST(storage_handler_all, on_get_clock_source)
{
    verify_sh<atdecc::aem::DescriptorClockSource>(
        atdecc::aem::DESCRIPTOR_CLOCK_SOURCE, atdecc::aem::DescriptorClockSource::LENGTH, &AemEntityHandler::on_get_clock_source);
}
TEST(storage_handler_all, on_get_clock_domain)
{
    verify_sh<atdecc::aem::DescriptorClockDomain>(
        atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, atdecc::aem::DescriptorClockDomain::LENGTH, &AemEntityHandler::on_get_clock_domain);
}
TEST(storage_handler_all, on_get_memory_object)
{
    verify_sh<atdecc::aem::DescriptorMemoryObject>(
        atdecc::aem::DESCRIPTOR_MEMORY_OBJECT,
        atdecc::aem::DescriptorMemoryObject::LENGTH,
        &AemEntityHandler::on_get_memory_object);
}
TEST(storage_handler_all, on_get_locale)
{
    verify_sh<atdecc::aem::DescriptorLocale>(
        atdecc::aem::DESCRIPTOR_LOCALE, atdecc::aem::DescriptorLocale::LENGTH, &AemEntityHandler::on_get_locale);
}
TEST(storage_handler_all, on_get_strings)
{
    verify_sh<atdecc::aem::DescriptorStrings>(
        atdecc::aem::DESCRIPTOR_STRINGS, atdecc::aem::DescriptorStrings::LENGTH, &AemEntityHandler::on_get_strings);
}
TEST(storage_handler_all, on_get_stream_port)
{
    verify_sh<atdecc::aem::DescriptorStreamPort>(
        atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT,
        atdecc::aem::DescriptorStreamPort::LENGTH,
        &AemEntityHandler::on_get_stream_port);
}
TEST(storage_handler_all, on_get_external_port)
{
    verify_sh<atdecc::aem::DescriptorExternalPort>(
        atdecc::aem::DESCRIPTOR_EXTERNAL_PORT_INPUT,
        atdecc::aem::DescriptorExternalPort::LENGTH,
        &AemEntityHandler::on_get_external_port);
}
TEST(storage_handler_all, on_get_internal_port)
{
    verify_sh<atdecc::aem::DescriptorInternalPort>(
        atdecc::aem::DESCRIPTOR_INTERNAL_PORT_INPUT,
        atdecc::aem::DescriptorInternalPort::LENGTH,
        &AemEntityHandler::on_get_internal_port);
}
TEST(storage_handler_all, on_get_audio_cluster)
{
    verify_sh<atdecc::aem::DescriptorAudioCluster>(
        atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER,
        atdecc::aem::DescriptorAudioCluster::MINIMUM_LENGTH,
        &AemEntityHandler::on_get_audio_cluster);
}
TEST(storage_handler_all, on_get_video_cluster)
{
    verify_sh<atdecc::aem::DescriptorVideoCluster>(
        atdecc::aem::DESCRIPTOR_VIDEO_CLUSTER,
        atdecc::aem::DescriptorVideoCluster::LENGTH,
        &AemEntityHandler::on_get_video_cluster);
}
TEST(storage_handler_all, on_get_sensor_cluster)
{
    verify_sh<atdecc::aem::DescriptorSensorCluster>(
        atdecc::aem::DESCRIPTOR_SENSOR_CLUSTER,
        atdecc::aem::DescriptorSensorCluster::LENGTH,
        &AemEntityHandler::on_get_sensor_cluster);
}
TEST(storage_handler_all, on_get_audio_map)
{
    verify_sh<DescriptorAudioMap>(DESCRIPTOR_AUDIO_MAP, DescriptorAudioMap::LENGTH, &AemEntityHandler::on_get_audio_map);
}
TEST(storage_handler_all, on_get_video_map)
{
    verify_sh<atdecc::aem::DescriptorVideoMap>(
        atdecc::aem::DESCRIPTOR_VIDEO_MAP, atdecc::aem::DescriptorVideoMap::LENGTH, &AemEntityHandler::on_get_video_map);
}
TEST(storage_handler_all, on_get_sensor_map)
{
    verify_sh<atdecc::aem::DescriptorSensorMap>(
        atdecc::aem::DESCRIPTOR_SENSOR_MAP, atdecc::aem::DescriptorSensorMap::LENGTH, &AemEntityHandler::on_get_sensor_map);
}
TEST(storage_handler_all, on_get_control)
{
    verify_sh<atdecc::aem::DescriptorControl>(
        atdecc::aem::DESCRIPTOR_CONTROL, atdecc::aem::DescriptorControl::LENGTH, &AemEntityHandler::on_get_control);
}
TEST(storage_handler_all, on_get_control_block)
{
    verify_sh<atdecc::aem::DescriptorControlBlock>(
        atdecc::aem::DESCRIPTOR_CONTROL_BLOCK,
        atdecc::aem::DescriptorControlBlock::MINIMUM_LENGTH,
        &AemEntityHandler::on_get_control_block);
}
TEST(storage_handler_all, on_get_signal_selector)
{
    verify_sh<atdecc::aem::DescriptorSignalSelector>(
        atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR,
        atdecc::aem::DescriptorSignalSelector::LENGTH,
        &AemEntityHandler::on_get_signal_selector);
}
TEST(storage_handler_all, on_get_mixer)
{
    verify_sh<atdecc::aem::DescriptorMixer>(
        atdecc::aem::DESCRIPTOR_MIXER, atdecc::aem::DescriptorMixer::LENGTH, &AemEntityHandler::on_get_mixer);
}
TEST(storage_handler_all, on_get_matrix)
{
    verify_sh<atdecc::aem::DescriptorMatrix>(
        atdecc::aem::DESCRIPTOR_MATRIX, atdecc::aem::DescriptorMatrix::LENGTH, &AemEntityHandler::on_get_matrix);
}
TEST(storage_handler_all, on_get_matrix_signal)
{
    verify_sh<atdecc::aem::DescriptorMatrixSignal>(
        atdecc::aem::DESCRIPTOR_MATRIX_SIGNAL,
        atdecc::aem::DescriptorMatrixSignal::LENGTH,
        &AemEntityHandler::on_get_matrix_signal);
}
TEST(storage_handler_all, on_get_signal_splitter)
{
    verify_sh<atdecc::aem::DescriptorSignalSplitter>(
        atdecc::aem::DESCRIPTOR_SIGNAL_SPLITTER,
        atdecc::aem::DescriptorSignalSplitter::LENGTH,
        &AemEntityHandler::on_get_signal_splitter);
}
TEST(storage_handler_all, on_get_signal_combiner)
{
    verify_sh<atdecc::aem::DescriptorSignalCombiner>(
        atdecc::aem::DESCRIPTOR_SIGNAL_COMBINER,
        atdecc::aem::DescriptorSignalCombiner::LENGTH,
        &AemEntityHandler::on_get_signal_combiner);
}
TEST(storage_handler_all, on_get_signal_demux)
{
    verify_sh<atdecc::aem::DescriptorSignalDemultiplexer>(
        atdecc::aem::DESCRIPTOR_SIGNAL_DEMULTIPLEXER,
        atdecc::aem::DescriptorSignalDemultiplexer::LENGTH,
        &AemEntityHandler::on_get_signal_demultiplexer);
}
TEST(storage_handler_all, on_get_signal_mux)
{
    verify_sh<atdecc::aem::DescriptorSignalMultiplexer>(
        atdecc::aem::DESCRIPTOR_SIGNAL_MULTIPLEXER,
        atdecc::aem::DescriptorSignalMultiplexer::LENGTH,
        &AemEntityHandler::on_get_signal_multiplexer);
}
TEST(storage_handler_all, on_get_signal_transcoder)
{
    verify_sh<atdecc::aem::DescriptorSignalTranscoder>(
        atdecc::aem::DESCRIPTOR_SIGNAL_TRANSCODER,
        atdecc::aem::DescriptorSignalTranscoder::MINIMUM_LENGTH,
        &AemEntityHandler::on_get_signal_transcoder);
}
TEST(storage_handler_all, on_get_timing)
{
    verify_sh<atdecc::aem::DescriptorTiming>(
        atdecc::aem::DESCRIPTOR_TIMING, atdecc::aem::DescriptorTiming::LENGTH, &AemEntityHandler::on_get_timing);
}
TEST(storage_handler_all, on_get_ptp_instance)
{
    verify_sh<atdecc::aem::DescriptorPtpInstance>(
        atdecc::aem::DESCRIPTOR_PTP_INSTANCE, atdecc::aem::DescriptorPtpInstance::LENGTH, &AemEntityHandler::on_get_ptp_instance);
}
TEST(storage_handler_all, on_get_ptp_port)
{
    verify_sh<atdecc::aem::DescriptorPtpPort>(
        atdecc::aem::DESCRIPTOR_PTP_PORT, atdecc::aem::DescriptorPtpPort::LENGTH, &AemEntityHandler::on_get_ptp_port);
}
TEST(storage_handler_all, on_get_configuration)
{
    verify_sh<DescriptorConfiguration>(
        DESCRIPTOR_CONFIGURATION, DescriptorConfiguration::LENGTH, &AemEntityHandler::on_get_configuration);
}

TEST(storage_handler_all, storage_accessor)
{
    auto blob = make_blob_with_entity("AccessorTest2");
    auto sr = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(sr.has_value());
    DescriptorStorageHandler handler{*sr};
    auto const& storage = handler.storage();
    auto desc = storage.get_descriptor(0, DESCRIPTOR_ENTITY, 0);
    EXPECT_TRUE(desc.has_value());
}

//
// All-descriptor-types smoke test.
//
// A handler that implements *every* on_get_X and returns true. The
// test then calls get_descriptor_for_wire for each descriptor type
// constant, which drives each per-type dispatch_fixed template
// instantiation in nanoavb_aem_entity_model.cpp and the corresponding
// virtual-function override. The assertion is that each call produces
// at least the fixed wire_size() worth of bytes — every overload is
// exercised.
//

namespace {

using statusbar::atdecc::aem::DescriptorAudioUnit;
using statusbar::atdecc::aem::DescriptorAvbInterface;
using statusbar::atdecc::aem::DescriptorClockDomain;
using statusbar::atdecc::aem::DescriptorClockSource;
using statusbar::atdecc::aem::DescriptorControl;
using statusbar::atdecc::aem::DescriptorControlBlock;
using statusbar::atdecc::aem::DescriptorExternalPort;
using statusbar::atdecc::aem::DescriptorInternalPort;
using statusbar::atdecc::aem::DescriptorJack;
using statusbar::atdecc::aem::DescriptorLocale;
using statusbar::atdecc::aem::DescriptorMatrix;
using statusbar::atdecc::aem::DescriptorMatrixSignal;
using statusbar::atdecc::aem::DescriptorMemoryObject;
using statusbar::atdecc::aem::DescriptorMixer;
using statusbar::atdecc::aem::DescriptorPtpInstance;
using statusbar::atdecc::aem::DescriptorPtpPort;
using statusbar::atdecc::aem::DescriptorSensorCluster;
using statusbar::atdecc::aem::DescriptorSensorMap;
using statusbar::atdecc::aem::DescriptorSensorUnit;
using statusbar::atdecc::aem::DescriptorSignalCombiner;
using statusbar::atdecc::aem::DescriptorSignalDemultiplexer;
using statusbar::atdecc::aem::DescriptorSignalMultiplexer;
using statusbar::atdecc::aem::DescriptorSignalSelector;
using statusbar::atdecc::aem::DescriptorSignalSplitter;
using statusbar::atdecc::aem::DescriptorSignalTranscoder;
using statusbar::atdecc::aem::DescriptorStreamPort;
using statusbar::atdecc::aem::DescriptorStrings;
using statusbar::atdecc::aem::DescriptorTiming;
using statusbar::atdecc::aem::DescriptorVideoCluster;
using statusbar::atdecc::aem::DescriptorVideoMap;
using statusbar::atdecc::aem::DescriptorVideoUnit;

using statusbar::atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER;
using statusbar::atdecc::aem::DESCRIPTOR_AUDIO_UNIT;
using statusbar::atdecc::aem::DESCRIPTOR_AVB_INTERFACE;
using statusbar::atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;
using statusbar::atdecc::aem::DESCRIPTOR_CLOCK_SOURCE;
using statusbar::atdecc::aem::DESCRIPTOR_CONTROL;
using statusbar::atdecc::aem::DESCRIPTOR_CONTROL_BLOCK;
using statusbar::atdecc::aem::DESCRIPTOR_EXTERNAL_PORT_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_INTERNAL_PORT_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_JACK_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_LOCALE;
using statusbar::atdecc::aem::DESCRIPTOR_MATRIX;
using statusbar::atdecc::aem::DESCRIPTOR_MATRIX_SIGNAL;
using statusbar::atdecc::aem::DESCRIPTOR_MEMORY_OBJECT;
using statusbar::atdecc::aem::DESCRIPTOR_MIXER;
using statusbar::atdecc::aem::DESCRIPTOR_PTP_INSTANCE;
using statusbar::atdecc::aem::DESCRIPTOR_PTP_PORT;
using statusbar::atdecc::aem::DESCRIPTOR_SENSOR_CLUSTER;
using statusbar::atdecc::aem::DESCRIPTOR_SENSOR_MAP;
using statusbar::atdecc::aem::DESCRIPTOR_SENSOR_UNIT;
using statusbar::atdecc::aem::DESCRIPTOR_SIGNAL_COMBINER;
using statusbar::atdecc::aem::DESCRIPTOR_SIGNAL_DEMULTIPLEXER;
using statusbar::atdecc::aem::DESCRIPTOR_SIGNAL_MULTIPLEXER;
using statusbar::atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR;
using statusbar::atdecc::aem::DESCRIPTOR_SIGNAL_SPLITTER;
using statusbar::atdecc::aem::DESCRIPTOR_SIGNAL_TRANSCODER;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_STRINGS;
using statusbar::atdecc::aem::DESCRIPTOR_TIMING;
using statusbar::atdecc::aem::DESCRIPTOR_VIDEO_CLUSTER;
using statusbar::atdecc::aem::DESCRIPTOR_VIDEO_MAP;
using statusbar::atdecc::aem::DESCRIPTOR_VIDEO_UNIT;

class AllDescriptorsHandler : public AemEntityHandler
{
  public:
    auto on_get_audio_unit(DescriptorId /*id*/, DescriptorAudioUnit& /*d*/) -> bool override { return true; }
    auto on_get_video_unit(DescriptorId /*id*/, DescriptorVideoUnit& /*d*/) -> bool override { return true; }
    auto on_get_sensor_unit(DescriptorId /*id*/, DescriptorSensorUnit& /*d*/) -> bool override { return true; }
    auto on_get_jack(DescriptorId /*id*/, DescriptorJack& /*d*/) -> bool override { return true; }
    auto on_get_avb_interface(DescriptorId /*id*/, DescriptorAvbInterface& /*d*/) -> bool override { return true; }
    auto on_get_clock_source(DescriptorId /*id*/, DescriptorClockSource& /*d*/) -> bool override { return true; }
    auto on_get_clock_domain(DescriptorId /*id*/, DescriptorClockDomain& /*d*/) -> bool override { return true; }
    auto on_get_memory_object(DescriptorId /*id*/, DescriptorMemoryObject& /*d*/) -> bool override { return true; }
    auto on_get_locale(DescriptorId /*id*/, DescriptorLocale& /*d*/) -> bool override { return true; }
    auto on_get_strings(DescriptorId /*id*/, DescriptorStrings& /*d*/) -> bool override { return true; }
    auto on_get_stream_port(DescriptorId /*id*/, DescriptorStreamPort& /*d*/) -> bool override { return true; }
    auto on_get_external_port(DescriptorId /*id*/, DescriptorExternalPort& /*d*/) -> bool override { return true; }
    auto on_get_internal_port(DescriptorId /*id*/, DescriptorInternalPort& /*d*/) -> bool override { return true; }
    auto on_get_audio_cluster(DescriptorId /*id*/, statusbar::atdecc::aem::DescriptorAudioCluster& /*d*/) -> bool override
    {
        return true;
    }
    auto on_get_video_cluster(DescriptorId /*id*/, DescriptorVideoCluster& /*d*/) -> bool override { return true; }
    auto on_get_sensor_cluster(DescriptorId /*id*/, DescriptorSensorCluster& /*d*/) -> bool override { return true; }
    auto on_get_video_map(DescriptorId /*id*/, DescriptorVideoMap& /*d*/) -> bool override { return true; }
    auto on_get_sensor_map(DescriptorId /*id*/, DescriptorSensorMap& /*d*/) -> bool override { return true; }
    auto on_get_control(DescriptorId /*id*/, DescriptorControl& /*d*/) -> bool override { return true; }
    auto on_get_control_block(DescriptorId /*id*/, DescriptorControlBlock& /*d*/) -> bool override { return true; }
    auto on_get_signal_selector(DescriptorId /*id*/, DescriptorSignalSelector& /*d*/) -> bool override { return true; }
    auto on_get_mixer(DescriptorId /*id*/, DescriptorMixer& /*d*/) -> bool override { return true; }
    auto on_get_matrix(DescriptorId /*id*/, DescriptorMatrix& /*d*/) -> bool override { return true; }
    auto on_get_matrix_signal(DescriptorId /*id*/, DescriptorMatrixSignal& /*d*/) -> bool override { return true; }
    auto on_get_signal_splitter(DescriptorId /*id*/, DescriptorSignalSplitter& /*d*/) -> bool override { return true; }
    auto on_get_signal_combiner(DescriptorId /*id*/, DescriptorSignalCombiner& /*d*/) -> bool override { return true; }
    auto on_get_signal_demultiplexer(DescriptorId /*id*/, DescriptorSignalDemultiplexer& /*d*/) -> bool override { return true; }
    auto on_get_signal_multiplexer(DescriptorId /*id*/, DescriptorSignalMultiplexer& /*d*/) -> bool override { return true; }
    auto on_get_signal_transcoder(DescriptorId /*id*/, DescriptorSignalTranscoder& /*d*/) -> bool override { return true; }
    auto on_get_timing(DescriptorId /*id*/, DescriptorTiming& /*d*/) -> bool override { return true; }
    auto on_get_ptp_instance(DescriptorId /*id*/, DescriptorPtpInstance& /*d*/) -> bool override { return true; }
    auto on_get_ptp_port(DescriptorId /*id*/, DescriptorPtpPort& /*d*/) -> bool override { return true; }
};

}  // namespace

TEST(aem_model_dispatch, all_descriptor_types_dispatch_through_handler)
{
    AllDescriptorsHandler handler;
    AemEntityModel model{handler};

    auto run_type = [&](uint16_t type) {
        std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
        auto const n = model.get_descriptor_for_wire(
            DescriptorRef{.configuration_index = 0, .descriptor_type = type, .descriptor_index = 0}, make_span(buf));
        EXPECT_TRUE(n > 0);
    };

    run_type(DESCRIPTOR_AUDIO_UNIT);
    run_type(DESCRIPTOR_VIDEO_UNIT);
    run_type(DESCRIPTOR_SENSOR_UNIT);
    run_type(DESCRIPTOR_JACK_INPUT);
    run_type(DESCRIPTOR_AVB_INTERFACE);
    run_type(DESCRIPTOR_CLOCK_SOURCE);
    run_type(DESCRIPTOR_MEMORY_OBJECT);
    run_type(DESCRIPTOR_LOCALE);
    run_type(DESCRIPTOR_STRINGS);
    run_type(DESCRIPTOR_STREAM_PORT_INPUT);
    run_type(DESCRIPTOR_EXTERNAL_PORT_INPUT);
    run_type(DESCRIPTOR_INTERNAL_PORT_INPUT);
    run_type(DESCRIPTOR_AUDIO_CLUSTER);
    run_type(DESCRIPTOR_VIDEO_CLUSTER);
    run_type(DESCRIPTOR_SENSOR_CLUSTER);
    run_type(DESCRIPTOR_VIDEO_MAP);
    run_type(DESCRIPTOR_SENSOR_MAP);
    run_type(DESCRIPTOR_CONTROL);
    run_type(DESCRIPTOR_SIGNAL_SELECTOR);
    run_type(DESCRIPTOR_MIXER);
    run_type(DESCRIPTOR_MATRIX);
    run_type(DESCRIPTOR_MATRIX_SIGNAL);
    run_type(DESCRIPTOR_SIGNAL_SPLITTER);
    run_type(DESCRIPTOR_SIGNAL_COMBINER);
    run_type(DESCRIPTOR_SIGNAL_DEMULTIPLEXER);
    run_type(DESCRIPTOR_SIGNAL_MULTIPLEXER);
    run_type(DESCRIPTOR_SIGNAL_TRANSCODER);
    run_type(DESCRIPTOR_CLOCK_DOMAIN);
    run_type(DESCRIPTOR_CONTROL_BLOCK);
    run_type(DESCRIPTOR_TIMING);
    run_type(DESCRIPTOR_PTP_INSTANCE);
    run_type(DESCRIPTOR_PTP_PORT);
}

// ===========================================================================
// General symbol-keyed SET/GET descriptor-value dispatch (the AEM command
// family: SET/GET_CONTROL, SET/GET_STREAM_FORMAT, ...). One handler pair serves
// them all, keyed by (command_type, symbol).
// ===========================================================================

namespace {
/// A storage-backed handler that stores a descriptor "value" and records the
/// command_type + symbol it was dispatched with.
class ValueHandler : public DescriptorStorageHandler
{
  public:
    using DescriptorStorageHandler::DescriptorStorageHandler;

    auto on_set_descriptor_value(uint16_t command_type, DescriptorId id, std::span<uint8_t const> value) -> uint8_t override
    {
        last_set_command = command_type;
        last_set_symbol = id.symbol;
        store.assign(value.begin(), value.end());
        return atdecc::AEM_STATUS_SUCCESS;
    }

    auto on_get_descriptor_value(
        uint16_t command_type, DescriptorId id, std::span<uint8_t const> /*request*/, std::span<uint8_t> out) -> size_t override
    {
        last_get_command = command_type;
        last_get_symbol = id.symbol;
        if (out.size() < store.size()) {
            return 0;
        }
        std::copy(store.begin(), store.end(), out.begin());
        return store.size();
    }

    std::vector<uint8_t> store{};
    uint16_t last_set_command{0};
    uint16_t last_get_command{0};
    uint32_t last_set_symbol{0xFFFFFFFFu};
    uint32_t last_get_symbol{0xFFFFFFFFu};
};
}  // namespace

TEST(aem_value_commands, set_then_get_round_trips_keyed_by_symbol)
{
    // make_blob_with_entity binds symbol 42 to the ENTITY descriptor (type 0). The
    // value commands are descriptor-type-agnostic -- they resolve the symbol for the
    // targeted (type, index) and pass it to the hook. Target ENTITY(0) for simplicity.
    auto blob = make_blob_with_entity("ValTest");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    ValueHandler handler{*storage};
    AemEntityModel model{handler};  // handler-only -> symbol resolves via the handler's storage

    // SET: descriptor_type(0) + descriptor_index(0) + value{0xAA,0xBB}
    std::array<uint8_t, 6> const set_cmd{0x00, 0x00, 0x00, 0x00, 0xAA, 0xBB};
    std::array<uint8_t, 64> out{};
    auto const sr = model.apply_set_descriptor_value(atdecc::AEM_COMMAND_SET_CONTROL, set_cmd, out);
    EXPECT_EQ(sr.status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(sr.size, set_cmd.size());  // response echoes the command
    EXPECT_EQ(handler.last_set_command, atdecc::AEM_COMMAND_SET_CONTROL);
    EXPECT_EQ(handler.last_set_symbol, 42u);  // resolved from the blob symbol table
    EXPECT_EQ(handler.store.size(), 2u);
    EXPECT_EQ(static_cast<int>(handler.store[0]), 0xAA);

    // GET: descriptor_type(0) + descriptor_index(0) -> response = type/index + value
    std::array<uint8_t, 4> const get_cmd{0x00, 0x00, 0x00, 0x00};
    std::array<uint8_t, 64> out2{};
    auto const n = model.get_descriptor_value_for_wire(atdecc::AEM_COMMAND_GET_CONTROL, get_cmd, out2);
    EXPECT_EQ(n, size_t{6});  // 4-byte type/index header + 2-byte value
    EXPECT_EQ(handler.last_get_command, atdecc::AEM_COMMAND_GET_CONTROL);
    EXPECT_EQ(handler.last_get_symbol, 42u);
    EXPECT_EQ(static_cast<int>(out2[4]), 0xAA);
    EXPECT_EQ(static_cast<int>(out2[5]), 0xBB);
}

TEST(aem_value_commands, unhandled_value_command_reports_not_implemented)
{
    // A handler that does not override the value hooks (read-only) -> NOT_IMPLEMENTED / 0.
    auto blob = make_blob_with_entity();
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    DescriptorStorageHandler handler{*storage};
    AemEntityModel model{handler};

    std::array<uint8_t, 6> const set_cmd{0, 0, 0, 0, 0, 0};
    std::array<uint8_t, 64> out{};
    EXPECT_EQ(
        model.apply_set_descriptor_value(atdecc::AEM_COMMAND_SET_CONTROL, set_cmd, out).status, atdecc::AEM_STATUS_NOT_IMPLEMENTED);
    std::array<uint8_t, 4> const get_cmd{0, 0, 0, 0};
    EXPECT_EQ(model.get_descriptor_value_for_wire(atdecc::AEM_COMMAND_GET_CONTROL, get_cmd, out), size_t{0});
}

// ===========================================================================
// Built-in entity-name GET_NAME / SET_NAME (DescriptorStorageHandler).
//
// A blob-backed handler that opts in via manage_entity_name() serves GET_NAME and
// SET_NAME for the ENTITY descriptor's entity_name (descriptor 0, name 0) with no
// per-entity code, reflects the current value in READ_DESCRIPTOR, fires the change
// callback, and rejects names for any other (descriptor, name_index).
// ===========================================================================

namespace {

/// Drive a single AEM command through AemCommandHandler::handle_command and return
/// {status, response bytes}. Mirrors the wire path a controller's command takes.
struct NameCmdResult
{
    uint8_t status{AEM_STATUS_SUCCESS};
    std::vector<uint8_t> bytes;
};

auto run_aem_command(AemCommandHandler& h, uint16_t cmd, std::span<uint8_t const> body) -> NameCmdResult
{
    atdecc::AemDu header{};
    header.init_command(cmd, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    std::array<uint8_t, MAX_AEM_RESPONSE_SIZE> buf{};
    auto const resp = h.handle_command(header, body, make_span(buf));
    return {.status = resp.status, .bytes = std::vector<uint8_t>(buf.data(), buf.data() + resp.size)};
}

/// GET_NAME command body: the 8-byte AemNameCommandPayload (type/index/name_index/config).
auto make_get_name_body(uint16_t descriptor_type, uint16_t descriptor_index, uint16_t name_index) -> std::vector<uint8_t>
{
    atdecc::aem::AemNameCommandPayload cmd{
        .descriptor_type = descriptor_type,
        .descriptor_index = descriptor_index,
        .name_index = name_index,
        .configuration_index = 0};
    std::vector<uint8_t> body(atdecc::aem::AemNameCommandPayload::LENGTH, 0);
    span_store(make_span(body), cmd);
    return body;
}

/// SET_NAME command body: the 72-byte AemNamePayload (8-byte header + 64-byte name).
auto make_set_name_body(uint16_t descriptor_type, uint16_t descriptor_index, uint16_t name_index, std::string_view name)
    -> std::vector<uint8_t>
{
    atdecc::aem::AemNamePayload payload{
        .descriptor_type = descriptor_type,
        .descriptor_index = descriptor_index,
        .name_index = name_index,
        .configuration_index = 0};
    span_copy(make_span(payload.name, {.start = 0}), make_const_span(name));
    std::vector<uint8_t> body(atdecc::aem::AemNamePayload::LENGTH, 0);
    span_store(make_span(body), payload);
    return body;
}

/// Parse a GET_NAME/SET_NAME wire response (an AemNamePayload) and return its name.
auto name_from_response(std::span<uint8_t const> bytes) -> std::string
{
    atdecc::aem::AemNamePayload resp{};
    span_load(resp, bytes);
    return std::string{AtdeccString{resp.name.data()}.as_string_view()};
}

}  // namespace

// A SET_NAME, or a SET_SAMPLING_RATE, to what is in force succeeds and has nothing for
// on_settings_changed to save; a change does.
TEST(entity_name, a_set_to_the_value_in_force_is_not_saved)
{
    auto blob = make_blob_with_entity("SeedName");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    handler.manage_entity_name(AtdeccString{"SeedName"});
    handler.set_on_entity_name_changed([](AtdeccString const&) { return AEM_STATUS_SUCCESS; });
    AemCommandHandler cmd_handler{handler};
    cmd_handler.set_send_response([](Eui48 const&, std::span<uint8_t const>) { return true; });
    int saves = 0;
    cmd_handler.set_on_settings_changed([&saves](uint16_t) { ++saves; });
    auto const set_name = [&cmd_handler](char const* name) {
        auto const body = make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, name);
        atdecc::AemDu header{};
        header.init_command(atdecc::AEM_COMMAND_SET_NAME, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
        std::vector<uint8_t> packet(atdecc::AemDu::LENGTH + body.size());
        span_store(std::span<uint8_t>{packet}.first(atdecc::AemDu::LENGTH), header);
        std::ranges::copy(body, packet.begin() + atdecc::AemDu::LENGTH);
        (void)cmd_handler.process_packet(Eui48{}, packet, Eui64{});
    };
    set_name("SeedName");
    EXPECT_EQ(saves, 0);
    set_name("LiveName");
    EXPECT_EQ(saves, 1);
    set_name("LiveName");
    EXPECT_EQ(saves, 1);
    // The same through a local rename (apply_local_name).
    EXPECT_EQ(cmd_handler.apply_local_name(make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, "LiveName")), AEM_STATUS_SUCCESS);
    EXPECT_EQ(saves, 1);
    EXPECT_EQ(cmd_handler.apply_local_name(make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, "LocalName")), AEM_STATUS_SUCCESS);
    EXPECT_EQ(saves, 2);
}

// Milan v1.3 5.4.2.11 and 5.4.2.12, SET_NAME and GET_NAME: as IEEE 1722.1-2021 7.4.17 and 7.4.18.
TEST(entity_name, get_set_round_trip_and_callback_and_read_descriptor)
{
    auto blob = make_blob_with_entity("SeedName");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler handler{*storage_result};
    handler.manage_entity_name(AtdeccString{"SeedName"});

    std::string changed_to;
    handler.set_on_entity_name_changed([&](AtdeccString const& n) {
        changed_to = std::string{n.as_string_view()};
        return AEM_STATUS_SUCCESS;
    });

    AemCommandHandler cmd_handler{handler};

    // GET_NAME of the seed value.
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_NAME, make_get_name_body(DESCRIPTOR_ENTITY, 0, 0));
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(get0.bytes.size(), atdecc::aem::AemNamePayload::LENGTH);
    EXPECT_EQ(name_from_response(get0.bytes), std::string{"SeedName"});

    // SET_NAME to a new value; the callback fires and the in-memory name updates.
    auto const set =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, "LiveName"));
    EXPECT_EQ(set.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(changed_to, std::string{"LiveName"});
    EXPECT_EQ(std::string{handler.entity_name().as_string_view()}, std::string{"LiveName"});

    // GET_NAME now returns the new value.
    auto const get1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_NAME, make_get_name_body(DESCRIPTOR_ENTITY, 0, 0));
    EXPECT_EQ(get1.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(name_from_response(get1.bytes), std::string{"LiveName"});

    // A name that is not well-formed UTF-8 (an ATDECC string is) is refused, the name in force kept.
    auto const malformed =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, "Caf\xC3\xA9 \x80"));
    EXPECT_EQ(malformed.status, AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(std::string{handler.entity_name().as_string_view()}, std::string{"LiveName"});

    // A body shorter than AemNamePayload is refused, not read past (found by nanoavb_aem_fuzzer).
    std::array<uint8_t, 2> const short_body{};
    EXPECT_NE(run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, short_body).status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(std::string{handler.entity_name().as_string_view()}, std::string{"LiveName"});

    // READ_DESCRIPTOR of the ENTITY now reflects the updated name too.
    AemEntityModel const model{handler, *storage_result};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> dbuf{};
    auto const dn = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0}, make_span(dbuf));
    EXPECT_EQ(dn, DescriptorEntity::wire_size());
    DescriptorEntity parsed{};
    span_load_padded(parsed, std::span<uint8_t const>{dbuf.data(), dn});
    EXPECT_EQ(std::string{parsed.entity_name.as_string_view()}, std::string{"LiveName"});
}

// Milan v1.3 5.4.2.11, SET_NAME: as IEEE 1722.1-2021 7.4.17.
TEST(entity_name, callback_rejection_keeps_old_name)
{
    auto blob = make_blob_with_entity("SeedName");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler handler{*storage_result};
    handler.manage_entity_name(AtdeccString{"SeedName"});
    handler.set_on_entity_name_changed([](AtdeccString const&) { return AEM_STATUS_NOT_IMPLEMENTED; });

    AemCommandHandler cmd_handler{handler};
    auto const set =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, "Rejected"));
    EXPECT_EQ(set.status, AEM_STATUS_NOT_IMPLEMENTED);
    // Rejected: the in-memory name is unchanged.
    EXPECT_EQ(std::string{handler.entity_name().as_string_view()}, std::string{"SeedName"});
}

// Milan v1.3 5.4.2.11, SET_NAME: as IEEE 1722.1-2021 7.4.17, whose names are UTF-8.
TEST(entity_name, a_name_that_is_not_utf8_is_refused_and_the_name_in_force_answered)
{
    // IEEE 1722.1-2021 Clause 7.4.17: the name is an ATDECC string, UTF-8 (RFC 3629 Section 4).
    auto blob = make_blob_with_entity("SeedName");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    handler.manage_entity_name(AtdeccString{"SeedName"});
    int changes = 0;
    handler.set_on_entity_name_changed([&changes](AtdeccString const&) {
        ++changes;
        return AEM_STATUS_SUCCESS;
    });
    AemCommandHandler cmd_handler{handler};

    std::string const cut_at_the_end = std::string(63, 'A') + "\xC3";  // all 64 octets, no NUL
    for (std::string_view const malformed :
         {std::string_view{"Caf\xC3"}, std::string_view{"\xC0\xAF"}, std::string_view{cut_at_the_end}}) {
        auto const set =
            run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, malformed));
        EXPECT_EQ(set.status, AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_EQ(set.bytes.size(), atdecc::aem::AemNamePayload::LENGTH);
        EXPECT_EQ(name_from_response(set.bytes), std::string{"SeedName"});  // the name in force
    }
    EXPECT_EQ(changes, 0);
    EXPECT_EQ(std::string{handler.entity_name().as_string_view()}, std::string{"SeedName"});

    std::string_view const well_formed{"Caf\xC3\xA9 \xF0\x9F\x8E\xB5"};
    auto const set =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, well_formed));
    EXPECT_EQ(set.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(handler.entity_name().as_string_view(), well_formed);
}

// Milan v1.3 5.4.2.11 and 5.4.2.12, SET_NAME and GET_NAME: as IEEE 1722.1-2021 7.4.17 and 7.4.18.
TEST(entity_name, a_name_is_kept_and_answered_zero_filled_after_its_first_nul)
{
    auto blob = make_blob_with_entity("SeedName");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    handler.manage_entity_name(AtdeccString{"SeedName"});
    std::vector<AtdeccString> told;
    handler.set_on_entity_name_changed([&told](AtdeccString const& name) {
        told.push_back(name);
        return AEM_STATUS_SUCCESS;
    });
    AemCommandHandler cmd_handler{handler};
    cmd_handler.set_profile(AemCommandHandler::Profile::milan13);

    auto const clean = make_set_name_body(DESCRIPTOR_ENTITY, 0, 0, "Stage");
    auto dirty = clean;
    dirty[atdecc::aem::AemNameCommandPayload::LENGTH + 9] = 0xFF;  // after the NUL ending "Stage"
    dirty.back() = 'A';
    auto const set = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, dirty);
    EXPECT_EQ(set.status, AEM_STATUS_SUCCESS);
    EXPECT_TRUE(set.bytes == clean);
    EXPECT_EQ(told.size(), size_t{1});
    EXPECT_TRUE(told.front().value == AtdeccString{"Stage"}.value);
    EXPECT_TRUE(
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_NAME, make_get_name_body(DESCRIPTOR_ENTITY, 0, 0)).bytes == clean);

    // The same name with other octets after its NUL is the name in force: answered, not applied again.
    dirty[atdecc::aem::AemNameCommandPayload::LENGTH + 20] = 0x7F;
    EXPECT_TRUE(run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, dirty).bytes == clean);
    EXPECT_EQ(told.size(), size_t{1});
}

// Milan v1.3 5.4.2.11 and 5.4.2.12, SET_NAME and GET_NAME: what an entity that keeps no names answers.
TEST(entity_name, unmanaged_field_reports_not_implemented)
{
    auto blob = make_blob_with_entity("SeedName");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler handler{*storage_result};
    handler.manage_entity_name(AtdeccString{"SeedName"});
    AemCommandHandler cmd_handler{handler};

    // group_name (name_index 1) is NOT the managed entity_name.
    auto const get_group = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_NAME, make_get_name_body(DESCRIPTOR_ENTITY, 0, 1));
    EXPECT_EQ(get_group.status, AEM_STATUS_NOT_IMPLEMENTED);

    auto const set_group =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_NAME, make_set_name_body(DESCRIPTOR_ENTITY, 0, 1, "Nope"));
    EXPECT_EQ(set_group.status, AEM_STATUS_NOT_IMPLEMENTED);
}

// Milan v1.3 5.4.2.12, GET_NAME: what an entity that keeps no names answers.
TEST(entity_name, unmanaged_handler_does_not_serve_entity_name)
{
    // Without manage_entity_name(), the handler serves no GET_NAME/SET_NAME at all.
    auto blob = make_blob_with_entity("SeedName");
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());

    DescriptorStorageHandler handler{*storage_result};  // not managed
    AemCommandHandler cmd_handler{handler};
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_NAME, make_get_name_body(DESCRIPTOR_ENTITY, 0, 0));
    EXPECT_EQ(get0.status, AEM_STATUS_NOT_IMPLEMENTED);
}

// ===========================================================================
// Built-in SIGNAL_SELECTOR (DescriptorStorageHandler).
//
// A blob-backed handler accepts SET_SIGNAL_SELECTOR for sources authored in
// the descriptor, stores the selection, and reflects it in
// GET_SIGNAL_SELECTOR and READ_DESCRIPTOR. Sources not in the descriptor's
// list are rejected; the change callback can veto.
// ===========================================================================

namespace {

using atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER;
using atdecc::aem::DESCRIPTOR_JACK_INPUT;
using atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR;
using atdecc::aem::DescriptorSignalSelector;

/// Build a blob with one SIGNAL_SELECTOR descriptor (index 0) offering two
/// sources: AUDIO_CLUSTER 0 and AUDIO_CLUSTER 1. Current/default = cluster 0.
auto make_blob_with_signal_selector() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr uint32_t desc_size = DescriptorSignalSelector::LENGTH + (size_t{2} * 6);  // 96 + sources
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + desc_size, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_SIGNAL_SELECTOR, desc_size, desc_offset);

    DescriptorSignalSelector desc{};
    desc.descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR;
    desc.sources_offset = DescriptorSignalSelector::LENGTH;
    desc.number_of_sources = 2;
    desc.current_signal = {.signal_type = DESCRIPTOR_AUDIO_CLUSTER, .signal_index = 0, .signal_output = 0};
    desc.default_signal = {.signal_type = DESCRIPTOR_AUDIO_CLUSTER, .signal_index = 0, .signal_output = 0};
    span_store(make_span(blob, {.start = desc_offset}), desc);

    // Two 6-byte sources: AUDIO_CLUSTER 0 and AUDIO_CLUSTER 1.
    size_t const src0 = desc_offset + DescriptorSignalSelector::LENGTH;
    auto const put_source = [&blob](size_t off, uint16_t type, uint16_t index, uint16_t output) {
        atdecc::aem::SignalSource const src{.signal_type = type, .signal_index = index, .signal_output = output};
        span_store(make_span(blob, {.start = off, .length = atdecc::aem::SignalSource::LENGTH}), src);
    };
    put_source(src0, DESCRIPTOR_AUDIO_CLUSTER, 0, 0);
    put_source(src0 + atdecc::aem::SignalSource::LENGTH, DESCRIPTOR_AUDIO_CLUSTER, 1, 0);
    return blob;
}

/// SET_SIGNAL_SELECTOR / GET_SIGNAL_SELECTOR command body via the wire
/// structs: the full AemSignalSelectorPayload on SET, header only on GET.
auto make_signal_selector_body(uint16_t descriptor_index, std::optional<std::array<uint16_t, 3>> const source = std::nullopt)
    -> std::vector<uint8_t>
{
    if (source) {
        atdecc::aem::AemSignalSelectorPayload const payload{
            .descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR,
            .descriptor_index = descriptor_index,
            .source = {.signal_type = (*source)[0], .signal_index = (*source)[1], .signal_output = (*source)[2]},
            .reserved = 0};
        std::vector<uint8_t> body(atdecc::aem::AemSignalSelectorPayload::LENGTH, 0);
        span_store(make_span(body), payload);
        return body;
    }
    atdecc::aem::AemGetSignalSelectorCommandPayload const payload{
        .descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR, .descriptor_index = descriptor_index};
    std::vector<uint8_t> body(atdecc::aem::AemGetSignalSelectorCommandPayload::LENGTH, 0);
    span_store(make_span(body), payload);
    return body;
}

/// The {signal_type, signal_index, signal_output} triple in a
/// SET/GET_SIGNAL_SELECTOR response.
auto response_source(std::span<uint8_t const> bytes) -> std::array<uint16_t, 3>
{
    atdecc::aem::AemSignalSelectorPayload payload{};
    span_load(payload, bytes.first(atdecc::aem::AemSignalSelectorPayload::LENGTH));
    return {payload.source.signal_type.get(), payload.source.signal_index.get(), payload.source.signal_output.get()};
}

}  // namespace

TEST(signal_selector, get_serves_blob_default_and_set_round_trips)
{
    auto blob = make_blob_with_signal_selector();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // GET before any SET: the blob's authored current (cluster 0).
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SIGNAL_SELECTOR, make_signal_selector_body(0));
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    // 4-byte descriptor header + source triple + reserved doublet.
    EXPECT_EQ(get0.bytes.size(), size_t{12});
    EXPECT_TRUE(response_source(get0.bytes) == (std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 0, 0}));

    // SET to the second authored source (cluster 1) succeeds and echoes.
    auto const set1 = run_aem_command(
        cmd_handler,
        atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR,
        make_signal_selector_body(0, std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 1, 0}));
    EXPECT_EQ(set1.status, AEM_STATUS_SUCCESS);
    EXPECT_TRUE(response_source(set1.bytes) == (std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 1, 0}));

    // GET reflects the new selection.
    auto const get1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SIGNAL_SELECTOR, make_signal_selector_body(0));
    EXPECT_EQ(get1.status, AEM_STATUS_SUCCESS);
    EXPECT_TRUE(response_source(get1.bytes) == (std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 1, 0}));

    // READ_DESCRIPTOR agrees: the served descriptor carries the runtime current.
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_SIGNAL_SELECTOR, .descriptor_index = 0},
        make_span(buf));
    EXPECT_TRUE(n >= DescriptorSignalSelector::LENGTH);
    DescriptorSignalSelector parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.current_signal.signal_index.get(), static_cast<uint16_t>(1));
}

TEST(signal_selector, source_not_in_descriptor_is_rejected)
{
    auto blob = make_blob_with_signal_selector();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // JACK_INPUT 0 is not one of the authored sources.
    auto const set = run_aem_command(
        cmd_handler,
        atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR,
        make_signal_selector_body(0, std::array<uint16_t, 3>{DESCRIPTOR_JACK_INPUT, 0, 0}));
    EXPECT_EQ(set.status, AEM_STATUS_BAD_ARGUMENTS);

    // A truncated value (no source triple) is also rejected.
    auto const short_set = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR, make_signal_selector_body(0));
    EXPECT_EQ(short_set.status, AEM_STATUS_BAD_ARGUMENTS);

    // Selection is unchanged.
    auto const get = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SIGNAL_SELECTOR, make_signal_selector_body(0));
    EXPECT_TRUE(response_source(get.bytes) == (std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 0, 0}));

    // A selector index the blob doesn't have: SET and GET both name the
    // missing descriptor (Table 7-141).
    auto const set_missing = run_aem_command(
        cmd_handler,
        atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR,
        make_signal_selector_body(7, std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 0, 0}));
    EXPECT_EQ(set_missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
    auto const get_missing = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SIGNAL_SELECTOR, make_signal_selector_body(7));
    EXPECT_EQ(get_missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
}

TEST(signal_selector, change_callback_gates_and_observes)
{
    auto blob = make_blob_with_signal_selector();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // A vetoing callback: the status propagates and the selection stays.
    handler.set_on_signal_selector_changed(
        [](uint16_t, atdecc::aem::SignalSource const&) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed = run_aem_command(
        cmd_handler,
        atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR,
        make_signal_selector_body(0, std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 1, 0}));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SIGNAL_SELECTOR, make_signal_selector_body(0));
    EXPECT_TRUE(response_source(get0.bytes) == (std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 0, 0}));

    // An accepting callback observes the validated request.
    static uint16_t seen_index = 0xFFFF;
    static uint16_t seen_signal_index = 0xFFFF;
    handler.set_on_signal_selector_changed([](uint16_t const descriptor_index, atdecc::aem::SignalSource const& src) -> uint8_t {
        seen_index = descriptor_index;
        seen_signal_index = src.signal_index.get();
        return AEM_STATUS_SUCCESS;
    });
    auto const accepted = run_aem_command(
        cmd_handler,
        atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR,
        make_signal_selector_body(0, std::array<uint16_t, 3>{DESCRIPTOR_AUDIO_CLUSTER, 1, 0}));
    EXPECT_EQ(accepted.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(seen_index, static_cast<uint16_t>(0));
    EXPECT_EQ(seen_signal_index, static_cast<uint16_t>(1));
}

// ===========================================================================
// Built-in MATRIX (DescriptorStorageHandler).
//
// A blob-backed handler seeds a width x height value grid from the MATRIX
// descriptor's authored current value, applies SET_MATRIX region writes
// (rep / direction / value_count / item_offset), and serves GET_MATRIX
// region reads.
// ===========================================================================

namespace {

using atdecc::aem::DESCRIPTOR_MATRIX;
using atdecc::aem::DescriptorMatrix;

/// Build a blob with one 2x2 MATRIX descriptor (index 0), LINEAR_INT32
/// points, one authored value entry with current = 7.
auto make_blob_with_matrix() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr uint32_t entry_size = 24;  // LINEAR_INT32: 5*4 + 4
    constexpr uint32_t desc_size = DescriptorMatrix::LENGTH + entry_size;
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + desc_size, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_MATRIX, desc_size, desc_offset);

    DescriptorMatrix desc{};
    desc.descriptor_type = DESCRIPTOR_MATRIX;
    desc.control_value_type = 0x0004;  // CONTROL_LINEAR_INT32
    desc.width = 2;
    desc.height = 2;
    desc.values_offset = DescriptorMatrix::LENGTH;
    desc.number_of_values = 1;
    span_store(make_span(blob, {.start = desc_offset}), desc);

    // Value entry: min=-60, max=12, step=1, default=0, current=7, unit, string.
    size_t const entry = desc_offset + DescriptorMatrix::LENGTH;
    auto put_i32 = [&blob](size_t off, int32_t v) {
        ieee::quadlet_t const q{static_cast<uint32_t>(v)};
        span_store(make_span(blob, {.start = off, .length = 4}), q);
    };
    put_i32(entry + 0, -60);
    put_i32(entry + 4, 12);
    put_i32(entry + 8, 1);
    put_i32(entry + 12, 0);
    put_i32(entry + 16, 7);  // current -> grid seed
    return blob;
}

/// SET_MATRIX / GET_MATRIX command body: descriptor header + region header
/// (+ int32 values for SET).
auto make_matrix_body(
    uint16_t descriptor_index,
    uint16_t column,
    uint16_t row,
    uint16_t width,
    uint16_t height,
    bool rep,
    uint16_t direction,
    uint16_t value_count,
    uint16_t item_offset,
    std::vector<int32_t> const& values = {}) -> std::vector<uint8_t>
{
    using atdecc::aem::AemMatrixPayloadHeader;

    std::vector<uint8_t> body(AemMatrixPayloadHeader::LENGTH + (4 * values.size()), 0);
    AemMatrixPayloadHeader header{
        .descriptor_type = DESCRIPTOR_MATRIX,
        .descriptor_index = descriptor_index,
        .matrix_column = column,
        .matrix_row = row,
        .region_width = width,
        .region_height = height,
        .rep_direction_value_count = 0,
        .item_offset = item_offset};
    header.set_rep_direction_value_count(rep, direction, value_count);
    span_store(make_span(body), header);
    size_t off = AemMatrixPayloadHeader::LENGTH;
    for (auto const v : values) {
        span_store(make_span(body, {.start = off, .length = 4}), ieee::quadlet_t{static_cast<uint32_t>(v)});
        off += 4;
    }
    return body;
}

/// Decode the int32 values from a GET/SET_MATRIX response (after the
/// 16-byte AemMatrixPayloadHeader).
auto response_matrix_values(std::span<uint8_t const> bytes) -> std::vector<int32_t>
{
    std::vector<int32_t> out;
    for (size_t off = atdecc::aem::AemMatrixPayloadHeader::LENGTH; (off + 4) <= bytes.size(); off += 4) {
        ieee::quadlet_t q{0};
        span_load(q, bytes.subspan(off, 4));
        out.push_back(static_cast<int32_t>(q.get()));
    }
    return out;
}

}  // namespace

TEST(matrix, get_serves_seeded_grid_and_set_region_writes)
{
    auto blob = make_blob_with_matrix();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // GET the whole 2x2 region (value_count 0 = all): every cell seeded to 7.
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MATRIX, make_matrix_body(0, 0, 0, 2, 2, false, 0, 0, 0));
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(get0.bytes.size(), size_t{16 + (4 * 4)});
    EXPECT_TRUE(response_matrix_values(get0.bytes) == (std::vector<int32_t>{7, 7, 7, 7}));
    // The echoed region header carries the actual returned count (4).
    EXPECT_EQ(get0.bytes[13], uint8_t{4});

    // SET the right column (1,0)-(1,1) to a repeating -5, filling vertically.
    auto const set1 = run_aem_command(
        cmd_handler,
        atdecc::AEM_COMMAND_SET_MATRIX,
        make_matrix_body(0, 1, 0, 1, 2, /*rep=*/true, /*direction=*/1, /*value_count=*/1, /*item_offset=*/0, {-5}));
    EXPECT_EQ(set1.status, AEM_STATUS_SUCCESS);

    // Row-major read-back: (0,0)=7 (1,0)=-5 (0,1)=7 (1,1)=-5.
    auto const get1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MATRIX, make_matrix_body(0, 0, 0, 2, 2, false, 0, 0, 0));
    EXPECT_TRUE(response_matrix_values(get1.bytes) == (std::vector<int32_t>{7, -5, 7, -5}));

    // Non-repeating horizontal list with item_offset 1: cells #1 and #2 in
    // row-major order get 21 and 22.
    auto const set2 = run_aem_command(
        cmd_handler,
        atdecc::AEM_COMMAND_SET_MATRIX,
        make_matrix_body(0, 0, 0, 2, 2, /*rep=*/false, /*direction=*/0, /*value_count=*/2, /*item_offset=*/1, {21, 22}));
    EXPECT_EQ(set2.status, AEM_STATUS_SUCCESS);
    auto const get2 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MATRIX, make_matrix_body(0, 0, 0, 2, 2, false, 0, 0, 0));
    EXPECT_TRUE(response_matrix_values(get2.bytes) == (std::vector<int32_t>{7, 21, 22, -5}));

    // The matrix_cell accessor sees the same values.
    std::array<uint8_t, 4> cell{};
    DescriptorRef const mref{.configuration_index = 0, .descriptor_type = DESCRIPTOR_MATRIX, .descriptor_index = 0};
    EXPECT_EQ(handler.matrix_cell(mref, 0, 1, cell), size_t{4});
    ieee::quadlet_t cell_value{0};
    span_load(cell_value, cell);
    EXPECT_EQ(static_cast<int32_t>(cell_value.get()), 22);
}

TEST(matrix, invalid_regions_and_callback_veto)
{
    auto blob = make_blob_with_matrix();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // Region exceeding the matrix bounds, reserved direction, zero-size
    // region, and truncated values are all rejected.
    for (auto const& bad :
         {make_matrix_body(0, 1, 0, 2, 2, false, 0, 1, 0, {1}),     // col 1 + width 2 > 2
          make_matrix_body(0, 0, 0, 2, 2, false, 2, 1, 0, {1}),     // direction 2 reserved
          make_matrix_body(0, 0, 0, 0, 2, false, 0, 1, 0, {1}),     // zero width
          make_matrix_body(0, 0, 0, 2, 2, false, 0, 4, 0, {1})}) {  // 4 values claimed, 1 sent
        auto const r = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MATRIX, bad);
        EXPECT_EQ(r.status, AEM_STATUS_BAD_ARGUMENTS);
    }

    // Unknown matrix index: SET and GET both name the missing descriptor (Table 7-141).
    auto const set_missing =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MATRIX, make_matrix_body(7, 0, 0, 1, 1, false, 0, 1, 0, {1}));
    EXPECT_EQ(set_missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
    auto const get_missing =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MATRIX, make_matrix_body(7, 0, 0, 1, 1, false, 0, 0, 0));
    EXPECT_EQ(get_missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);

    // A vetoing change callback rejects the write and the grid is untouched.
    // The callback sees the full pending write, including the incoming value.
    static uint16_t seen_matrix_index = 0xFFFF;
    static uint16_t seen_region_width = 0;
    static int32_t seen_value = 0;
    handler.set_on_matrix_changed(
        [](uint16_t const descriptor_index, DescriptorStorageHandler::MatrixWrite const& write) -> uint8_t {
            seen_matrix_index = descriptor_index;
            seen_region_width = write.region.width;
            if (write.values.size() >= 4) {
                ieee::quadlet_t q{0};
                span_load(q, write.values.first(4));
                seen_value = static_cast<int32_t>(q.get());
            }
            return atdecc::AEM_STATUS_NOT_SUPPORTED;
        });
    auto const vetoed =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MATRIX, make_matrix_body(0, 0, 0, 2, 2, true, 0, 1, 0, {99}));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(seen_matrix_index, static_cast<uint16_t>(0));
    EXPECT_EQ(seen_region_width, static_cast<uint16_t>(2));
    EXPECT_EQ(seen_value, 99);
    auto const get = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MATRIX, make_matrix_body(0, 0, 0, 2, 2, false, 0, 0, 0));
    EXPECT_TRUE(response_matrix_values(get.bytes) == (std::vector<int32_t>{7, 7, 7, 7}));
}

// ===========================================================================
// CLOCK_SOURCE built-in (kit phase 3c): SET_CLOCK_SOURCE validated against the
// CLOCK_DOMAIN's authored clock_sources, selection in RAM, reflected by
// GET_CLOCK_SOURCE and READ_DESCRIPTOR; the change callback can veto — the
// hook where an entity actually re-clocks (e.g. onto a CRF recovery).
// ===========================================================================

namespace {

using atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;
using atdecc::aem::DescriptorClockDomain;

/// Build a blob with one CLOCK_DOMAIN descriptor (index 0) offering two clock
/// sources: indices 0 and 1. Authored current = 0.
auto make_blob_with_clock_domain() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr uint32_t desc_size = DescriptorClockDomain::LENGTH + (size_t{2} * 2);  // 76 + two source doublets
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + desc_size, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_CLOCK_DOMAIN, desc_size, desc_offset);

    DescriptorClockDomain desc{};
    desc.descriptor_type = DESCRIPTOR_CLOCK_DOMAIN;
    desc.clock_source_index = 0;
    desc.clock_sources_offset = DescriptorClockDomain::LENGTH;
    desc.clock_sources_count = 2;
    // Only the 76-byte fixed header goes in the blob; the source doublets are
    // authored by hand below, so truncate the in-memory struct via span_copy.
    span_copy(make_span(blob, {.start = desc_offset, .length = DescriptorClockDomain::LENGTH}), make_const_span(desc));

    // Two clock-source doublets: 0 and 1.
    size_t const src0 = desc_offset + DescriptorClockDomain::LENGTH;
    blob[src0 + 3] = 0x01;  // second entry: clock source index 1
    return blob;
}

/// SET/GET_CLOCK_SOURCE command body via the wire struct
/// (atdecc::aem::AemClockSourcePayload): descriptor type/index, plus the
/// requested clock_source_index + reserved on SET.
auto make_clock_source_body(uint16_t descriptor_index, std::optional<uint16_t> const clock_source = std::nullopt)
    -> std::vector<uint8_t>
{
    atdecc::aem::AemClockSourcePayload payload{
        .descriptor_type = DESCRIPTOR_CLOCK_DOMAIN,
        .descriptor_index = descriptor_index,
        .clock_source_index = clock_source.value_or(0),
        .reserved = 0};
    std::vector<uint8_t> body(atdecc::aem::AemClockSourcePayload::LENGTH, 0);
    span_store(make_span(body), payload);
    if (!clock_source) {
        body.resize(atdecc::aem::AemControlPayloadHeader::LENGTH);  // GET: type/index only
    }
    return body;
}

/// The clock_source_index in a SET/GET_CLOCK_SOURCE response.
auto response_clock_source(std::span<uint8_t const> bytes) -> uint16_t
{
    atdecc::aem::AemClockSourcePayload payload{};
    span_load(payload, bytes.first(atdecc::aem::AemClockSourcePayload::LENGTH));
    return payload.clock_source_index;
}

}  // namespace

// Milan v1.3 5.4.2.15 and 5.4.2.16, SET_CLOCK_SOURCE and GET_CLOCK_SOURCE: for each clock domain, as IEEE 1722.1-2021
// 7.4.23 and 7.4.24.
TEST(clock_source, get_serves_blob_default_and_set_round_trips)
{
    auto blob = make_blob_with_clock_domain();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // GET before any SET: the blob's authored clock_source_index (0).
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CLOCK_SOURCE, make_clock_source_body(0));
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(get0.bytes.size(), size_t{8});  // 4-byte descriptor header + index + reserved
    EXPECT_EQ(response_clock_source(get0.bytes), static_cast<uint16_t>(0));

    // SET to the second authored source succeeds and echoes.
    auto const set1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, make_clock_source_body(0, uint16_t{1}));
    EXPECT_EQ(set1.status, AEM_STATUS_SUCCESS);

    // GET reflects the new selection.
    auto const get1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CLOCK_SOURCE, make_clock_source_body(0));
    EXPECT_EQ(get1.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response_clock_source(get1.bytes), static_cast<uint16_t>(1));

    // READ_DESCRIPTOR agrees: the served CLOCK_DOMAIN carries the runtime current.
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0}, make_span(buf));
    EXPECT_TRUE(n >= DescriptorClockDomain::LENGTH);
    DescriptorClockDomain parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.clock_source_index.get(), static_cast<uint16_t>(1));
}

// Milan v1.3 5.4.2.15, SET_CLOCK_SOURCE: as IEEE 1722.1-2021 7.4.23.
TEST(clock_source, invalid_source_rejected_and_callback_gates)
{
    auto blob = make_blob_with_clock_domain();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // Index 5 is not one of the domain's authored sources.
    auto const bad = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, make_clock_source_body(0, uint16_t{5}));
    EXPECT_EQ(bad.status, AEM_STATUS_BAD_ARGUMENTS);

    // A missing CLOCK_DOMAIN index names the missing descriptor.
    auto const missing = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, make_clock_source_body(7, uint16_t{0}));
    EXPECT_EQ(missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);

    // A vetoing callback: the status propagates and the selection stays 0.
    handler.set_on_clock_source_changed([](uint16_t, uint16_t) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, make_clock_source_body(0, uint16_t{1}));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CLOCK_SOURCE, make_clock_source_body(0));
    EXPECT_EQ(response_clock_source(get0.bytes), static_cast<uint16_t>(0));

    // An accepting callback observes the validated request — the hook where
    // the entity swaps its media clock's rate source (e.g. CRF recovery).
    static uint16_t seen_domain = 0xFFFF;
    static uint16_t seen_source = 0xFFFF;
    handler.set_on_clock_source_changed([](uint16_t domain, uint16_t source) -> uint8_t {
        seen_domain = domain;
        seen_source = source;
        return AEM_STATUS_SUCCESS;
    });
    auto const ok = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, make_clock_source_body(0, uint16_t{1}));
    EXPECT_EQ(ok.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(seen_domain, static_cast<uint16_t>(0));
    EXPECT_EQ(seen_source, static_cast<uint16_t>(1));
    EXPECT_EQ(
        *handler.current_clock_source(
            DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0}),
        static_cast<uint16_t>(1));
}

// ===========================================================================
// MIXER built-in (kit phase 4b): SET_MIXER validates the incoming value size
// against the mixer's linear control_value_type, offers it to the change
// callback, stores it in RAM (seeded from the authored `current`); GET_MIXER
// serves the stored value back.
// ===========================================================================

namespace {

using atdecc::aem::DESCRIPTOR_MIXER;
using atdecc::aem::DescriptorMixer;

constexpr int32_t MIXER_AUTHORED_CURRENT = 7;

/// Build a blob with one MIXER descriptor (index 0): LINEAR_INT32 value,
/// two sources, one value entry (min=-60, max=12, step=1, default=0,
/// current=MIXER_AUTHORED_CURRENT, unit, string).
auto make_blob_with_mixer() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr size_t elem = 4;                            // LINEAR_INT32
    constexpr size_t sources_bytes = size_t{2} * 6;       // two signal triples
    constexpr size_t value_entry_bytes = (5 * elem) + 4;  // min..current + unit + string
    constexpr uint32_t desc_size = DescriptorMixer::LENGTH + sources_bytes + value_entry_bytes;
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + desc_size, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_MIXER, desc_size, desc_offset);

    DescriptorMixer desc{};
    desc.descriptor_type = DESCRIPTOR_MIXER;
    desc.control_value_type = 0x0004;  // CONTROL_LINEAR_INT32
    desc.sources_offset = DescriptorMixer::LENGTH;
    desc.number_of_sources = 2;
    desc.value_offset = DescriptorMixer::LENGTH + sources_bytes;
    span_store(make_span(blob, {.start = desc_offset}), desc);

    // Value entry after the (zeroed) source triples.
    size_t const entry = desc_offset + DescriptorMixer::LENGTH + sources_bytes;
    auto const put_i32 = [&blob](size_t off, int32_t v) {
        ieee::quadlet_t const q{static_cast<uint32_t>(v)};
        span_store(make_span(blob, {.start = off, .length = 4}), q);
    };
    put_i32(entry + (0 * elem), -60);                     // min
    put_i32(entry + (1 * elem), 12);                      // max
    put_i32(entry + (2 * elem), 1);                       // step
    put_i32(entry + (3 * elem), 0);                       // default
    put_i32(entry + (4 * elem), MIXER_AUTHORED_CURRENT);  // current
    return blob;
}

/// SET/GET_MIXER command body via the wire structs: the 4-byte
/// AemMixerPayloadHeader, plus the new LINEAR_INT32 value on SET.
auto make_mixer_body(uint16_t descriptor_index, std::optional<int32_t> const value = std::nullopt) -> std::vector<uint8_t>
{
    atdecc::aem::AemMixerPayloadHeader header{.descriptor_type = DESCRIPTOR_MIXER, .descriptor_index = descriptor_index};
    std::vector<uint8_t> body(atdecc::aem::AemMixerPayloadHeader::LENGTH + (value ? 4 : 0), 0);
    span_store(make_span(body), header);
    if (value) {
        ieee::quadlet_t const q{static_cast<uint32_t>(*value)};
        span_store(make_span(body, {.start = atdecc::aem::AemMixerPayloadHeader::LENGTH}), q);
    }
    return body;
}

/// The mixer value in a SET/GET_MIXER response.
auto response_mixer_value(std::span<uint8_t const> bytes) -> int32_t
{
    ieee::quadlet_t q{};
    span_load(q, bytes.subspan(atdecc::aem::AemMixerPayloadHeader::LENGTH, 4));
    return static_cast<int32_t>(q.get());
}

}  // namespace

TEST(mixer, get_serves_authored_current_and_set_round_trips)
{
    auto blob = make_blob_with_mixer();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // GET before any SET: the blob's authored current value.
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MIXER, make_mixer_body(0));
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(get0.bytes.size(), size_t{8});  // 4-byte descriptor header + int32 value
    EXPECT_EQ(response_mixer_value(get0.bytes), MIXER_AUTHORED_CURRENT);

    // SET a new value succeeds and GET reflects it.
    auto const set1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MIXER, make_mixer_body(0, int32_t{-42}));
    EXPECT_EQ(set1.status, AEM_STATUS_SUCCESS);
    auto const get1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MIXER, make_mixer_body(0));
    EXPECT_EQ(get1.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response_mixer_value(get1.bytes), int32_t{-42});
}

TEST(mixer, invalid_writes_rejected_and_callback_gates)
{
    auto blob = make_blob_with_mixer();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // A missing MIXER index names the missing descriptor.
    auto const missing = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MIXER, make_mixer_body(7, int32_t{1}));
    EXPECT_EQ(missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);

    // An undersized value (header only) is rejected.
    auto const undersized = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MIXER, make_mixer_body(0));
    EXPECT_EQ(undersized.status, AEM_STATUS_BAD_ARGUMENTS);

    // A vetoing callback: the status propagates and the value stays authored.
    handler.set_on_mixer_changed([](uint16_t, std::span<uint8_t const>) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MIXER, make_mixer_body(0, int32_t{3}));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_MIXER, make_mixer_body(0));
    EXPECT_EQ(response_mixer_value(get0.bytes), MIXER_AUTHORED_CURRENT);

    // An accepting callback observes the validated value bytes — the hook
    // where the entity applies the new mix value to its DSP.
    static uint16_t seen_index = 0xFFFF;
    static int32_t seen_value = 0;
    handler.set_on_mixer_changed([](uint16_t index, std::span<uint8_t const> value) -> uint8_t {
        seen_index = index;
        ieee::quadlet_t q{};
        span_load(q, value.first(4));
        seen_value = static_cast<int32_t>(q.get());
        return AEM_STATUS_SUCCESS;
    });
    auto const ok = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_MIXER, make_mixer_body(0, int32_t{-9}));
    EXPECT_EQ(ok.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(seen_index, static_cast<uint16_t>(0));
    EXPECT_EQ(seen_value, int32_t{-9});
}

// ===========================================================================
// STREAM lifecycle built-ins (kit phase 5): SET_STREAM_FORMAT validated
// against the authored formats, START/STOP_STREAMING latched per stream,
// SET_SAMPLING_RATE validated against the AUDIO_UNIT's authored rates —
// all veto-able, all reflected by the GET twins and READ_DESCRIPTOR.
// ===========================================================================

namespace {

using atdecc::aem::DescriptorAudioUnit;
using atdecc::aem::DescriptorStream;

constexpr uint64_t STREAM_FMT_A = 0x0205022002006000ULL;  // authored current
constexpr uint64_t STREAM_FMT_B = 0x0205041802006000ULL;  // in the formats trailer
constexpr uint64_t STREAM_FMT_X = 0x1111111111111111ULL;  // not authored anywhere

// FMT_A is AAF, 48 kHz, 32 bit integer, 8 channels of 6 samples. The same
// with another channel count, and the "up to" entry that describes them all.
constexpr auto stream_fmt_a_of(uint64_t const channels) noexcept -> uint64_t
{
    return (STREAM_FMT_A & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (channels << 22);
}
constexpr uint64_t STREAM_FMT_A_UP_TO_8 = STREAM_FMT_A | avtp::AAF_STREAM_FORMAT_UT_BIT;

/// Blob with one STREAM_OUTPUT (index 0): current_format = FMT_A, formats
/// trailer = {FMT_A, @p second}.
auto make_blob_with_stream_output(uint64_t const second = STREAM_FMT_B) -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr size_t formats_bytes = size_t{2} * 8;
    constexpr uint32_t desc_size = DescriptorStream::LENGTH + formats_bytes;
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + desc_size, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_STREAM_OUTPUT, desc_size, desc_offset);

    DescriptorStream desc{};
    desc.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
    desc.formats_offset = DescriptorStream::LENGTH;
    desc.number_of_formats = 2;
    // Only the fixed wire header goes in the blob; the formats trailer is
    // authored by hand below.
    span_copy(make_span(blob, {.start = desc_offset, .length = DescriptorStream::LENGTH}), make_const_span(desc));
    span_store(
        make_span(blob, {.start = desc_offset + offsetof(DescriptorStream, current_format), .length = 8}),
        ieee::octlet_t{STREAM_FMT_A});
    span_store(make_span(blob, {.start = desc_offset + DescriptorStream::LENGTH, .length = 8}), ieee::octlet_t{STREAM_FMT_A});
    span_store(make_span(blob, {.start = desc_offset + DescriptorStream::LENGTH + 8, .length = 8}), ieee::octlet_t{second});
    return blob;
}

/// SET/GET_STREAM_FORMAT command body via the wire structs.
auto make_stream_format_body(uint16_t descriptor_index, std::optional<uint64_t> const format = std::nullopt) -> std::vector<uint8_t>
{
    if (format) {
        atdecc::aem::AemStreamFormatPayload const header{
            .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = descriptor_index};
        std::vector<uint8_t> body(atdecc::aem::AemStreamFormatPayload::LENGTH, 0);
        span_store(make_span(body), header);
        span_store(
            make_span(body, {.start = offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)}), ieee::octlet_t{*format});
        return body;
    }
    atdecc::aem::AemGetStreamFormatCommandPayload const cmd{
        .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = descriptor_index};
    std::vector<uint8_t> body(atdecc::aem::AemGetStreamFormatCommandPayload::LENGTH, 0);
    span_store(make_span(body), cmd);
    return body;
}

/// The format word in a SET/GET_STREAM_FORMAT response.
auto response_stream_format(std::span<uint8_t const> bytes) -> uint64_t
{
    ieee::octlet_t fmt{0};
    span_load(fmt, bytes.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format), 8));
    return fmt.get();
}

/// START/STOP_STREAMING command body (AemStreamingPayload: type + index).
auto make_streaming_body(uint16_t descriptor_index) -> std::vector<uint8_t>
{
    atdecc::aem::AemStreamingPayload const cmd{.descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = descriptor_index};
    std::vector<uint8_t> body(atdecc::aem::AemStreamingPayload::LENGTH, 0);
    span_store(make_span(body), cmd);
    return body;
}

/// Blob with one AUDIO_UNIT (index 0): current rate 48000, authored rates
/// trailer = {48000, 96000}.
auto make_blob_with_audio_unit() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr size_t rates_bytes = size_t{2} * 4;
    constexpr uint32_t desc_size = DescriptorAudioUnit::LENGTH + rates_bytes;
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + desc_size, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_AUDIO_UNIT, desc_size, desc_offset);

    DescriptorAudioUnit desc{};
    desc.descriptor_type = DESCRIPTOR_AUDIO_UNIT;
    desc.current_sampling_rate = 48000;
    desc.sampling_rates_offset = DescriptorAudioUnit::LENGTH;
    desc.sampling_rates_count = 2;
    span_copy(make_span(blob, {.start = desc_offset, .length = DescriptorAudioUnit::LENGTH}), make_const_span(desc));
    span_store(make_span(blob, {.start = desc_offset + DescriptorAudioUnit::LENGTH, .length = 4}), ieee::quadlet_t{48000});
    span_store(make_span(blob, {.start = desc_offset + DescriptorAudioUnit::LENGTH + 4, .length = 4}), ieee::quadlet_t{96000});
    return blob;
}

/// SET/GET_SAMPLING_RATE command body via the wire structs.
auto make_sampling_rate_body(uint16_t descriptor_index, std::optional<uint32_t> const rate = std::nullopt) -> std::vector<uint8_t>
{
    if (rate) {
        atdecc::aem::AemSamplingRatePayload const payload{
            .descriptor_type = DESCRIPTOR_AUDIO_UNIT, .descriptor_index = descriptor_index, .sampling_rate = *rate};
        std::vector<uint8_t> body(atdecc::aem::AemSamplingRatePayload::LENGTH, 0);
        span_store(make_span(body), payload);
        return body;
    }
    atdecc::aem::AemGetSamplingRateCommandPayload const cmd{
        .descriptor_type = DESCRIPTOR_AUDIO_UNIT, .descriptor_index = descriptor_index};
    std::vector<uint8_t> body(atdecc::aem::AemGetSamplingRateCommandPayload::LENGTH, 0);
    span_store(make_span(body), cmd);
    return body;
}

/// The rate in a SET/GET_SAMPLING_RATE response.
auto response_sampling_rate(std::span<uint8_t const> bytes) -> uint32_t
{
    atdecc::aem::AemSamplingRatePayload payload{};
    span_load(payload, bytes.first(atdecc::aem::AemSamplingRatePayload::LENGTH));
    return payload.sampling_rate.get();
}

}  // namespace

namespace {

constexpr int32_t CONTROL_AUTHORED_CURRENT = 7;

/// Build a blob with one CONTROL descriptor (index 0): one LINEAR_INT32 value
/// entry, min -60, max 12, step 1, default 0, current CONTROL_AUTHORED_CURRENT.
auto make_blob_with_control() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr size_t elem = 4;
    constexpr size_t value_entry_bytes = (5 * elem) + 4;  // min..current + unit + string
    constexpr uint32_t desc_size = DescriptorControl::LENGTH + value_entry_bytes;
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    // The struct carries its whole value_details buffer, so store it into a
    // blob that has room for all of it and cut the blob to the wire size after.
    std::vector<uint8_t> blob(desc_offset + sizeof(DescriptorControl), 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_CONTROL, desc_size, desc_offset);

    DescriptorControl desc{};
    desc.descriptor_type = DESCRIPTOR_CONTROL;
    desc.control_value_type = 0x0004;  // CONTROL_LINEAR_INT32
    desc.values_offset = DescriptorControl::LENGTH;
    desc.number_of_values = 1;
    span_store(make_span(blob, {.start = desc_offset}), desc);
    blob.resize(desc_offset + desc_size);

    size_t const entry = desc_offset + DescriptorControl::LENGTH;
    auto const put_i32 = [&blob](size_t off, int32_t v) {
        ieee::quadlet_t const q{static_cast<uint32_t>(v)};
        span_store(make_span(blob, {.start = off, .length = 4}), q);
    };
    put_i32(entry + (0 * elem), -60);                       // min
    put_i32(entry + (1 * elem), 12);                        // max
    put_i32(entry + (2 * elem), 1);                         // step
    put_i32(entry + (3 * elem), 0);                         // default
    put_i32(entry + (4 * elem), CONTROL_AUTHORED_CURRENT);  // current
    return blob;
}

/// The int32 at @p offset of a response body.
auto i32_at(std::span<uint8_t const> bytes, size_t const offset) -> int32_t
{
    ieee::quadlet_t q{};
    span_load(q, bytes.subspan(offset, 4));
    return static_cast<int32_t>(q.get());
}

/// The doublet at @p offset of @p bytes; 0 when they end before it.
auto u16_at(std::span<uint8_t const> bytes, size_t const offset) -> uint16_t
{
    if (bytes.size() < (offset + 2)) {
        return 0;
    }
    ieee::doublet_t raw{};
    span_load(raw, bytes.subspan(offset, 2));
    return raw.get();
}

/// The items an array control of make_blob_with_array_control() authors.
constexpr std::array<int32_t, 3> ARRAY_AUTHORED{7, 8, 9};

/// Build a blob with one CONTROL descriptor (index 0) of CONTROL_ARRAY_INT32: minimum -60, maximum 12,
/// step 1 and default 0 for every item, a unit and a string, then three items, ARRAY_AUTHORED (IEEE
/// 1722.1-2021 7.3.6.2.3, Table 7-124). Read only when @p read_only.
auto make_blob_with_array_control(bool const read_only) -> std::vector<uint8_t>
{
    constexpr uint32_t toc_entry_size = 12;
    constexpr size_t elem = 4;
    constexpr uint32_t desc_size = DescriptorControl::LENGTH + ((4 + ARRAY_AUTHORED.size()) * elem) + 4;
    constexpr uint32_t desc_offset = 20 + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + sizeof(DescriptorControl), 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_CONTROL, desc_size, desc_offset);
    DescriptorControl desc{};
    desc.descriptor_type = DESCRIPTOR_CONTROL;
    desc.control_value_type =
        static_cast<uint16_t>(atdecc::aem::CONTROL_ARRAY_INT32 | (read_only ? atdecc::aem::CONTROL_VALUE_TYPE_READONLY_FLAG : 0));
    desc.values_offset = DescriptorControl::LENGTH;
    desc.number_of_values = static_cast<uint16_t>(ARRAY_AUTHORED.size());
    span_store(make_span(blob, {.start = desc_offset}), desc);
    blob.resize(desc_offset + desc_size);

    size_t const details = desc_offset + DescriptorControl::LENGTH;
    auto const put_i32 = [&blob](size_t off, int32_t v) {
        span_store(make_span(blob, {.start = off, .length = 4}), ieee::quadlet_t{static_cast<uint32_t>(v)});
    };
    put_i32(details + (0 * elem), -60);  // minimum
    put_i32(details + (1 * elem), 12);   // maximum
    put_i32(details + (2 * elem), 1);    // step
    put_i32(details + (3 * elem), 0);    // default
    for (size_t i = 0; i < ARRAY_AUTHORED.size(); ++i) {
        put_i32(details + (4 * elem) + 4 + (i * elem), ARRAY_AUTHORED[i]);
    }
    return blob;
}

/// The octets a SET_CONTROL or a measurement carries for the items @p items.
auto array_items(std::vector<int32_t> const& items) -> std::vector<uint8_t>
{
    std::vector<uint8_t> octets(items.size() * 4, 0);
    for (size_t i = 0; i < items.size(); ++i) {
        span_store(make_span(octets, {.start = i * 4, .length = 4}), ieee::quadlet_t{static_cast<uint32_t>(items[i])});
    }
    return octets;
}

/// A SET_CONTROL body of CONTROL 0 with the items @p items.
auto set_array_body(std::vector<int32_t> const& items) -> std::vector<uint8_t>
{
    std::vector<uint8_t> body{0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    std::ranges::copy(array_items(items), std::back_inserter(body));
    return body;
}

/// The three items at @p offset of a response body.
auto items_at(std::span<uint8_t const> bytes, size_t const offset) -> std::array<int32_t, 3>
{
    return {i32_at(bytes, offset), i32_at(bytes, offset + 4), i32_at(bytes, offset + 8)};
}

}  // namespace

// IEEE 1722.1-2021 7.3.6.1: the u bit of control_value_type says the "Control value stated in this
// descriptor is not known or does not yet exist". An entity that could not measure a control says so, and
// READ_DESCRIPTOR serves the bit set until it says the values are known. It is run-time state: the blob
// the model is, and so the entity model ID made from it, are what they were, and GET_CONTROL, which
// carries values alone, answers as before.
TEST(control, an_entity_says_when_a_controls_values_are_not_known)
{
    auto blob = make_blob_with_array_control(true);
    auto const authored_blob = blob;
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    std::array<uint8_t, 4> const get_body{0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    std::array<uint8_t, 8> const read_body{0x00, 0x00, 0x00, 0x00, 0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    // In a READ_DESCRIPTOR response: 4 octets, then the descriptor.
    constexpr size_t value_type = 4 + offsetof(DescriptorControl, control_value_type);
    constexpr uint16_t known = atdecc::aem::CONTROL_VALUE_TYPE_READONLY_FLAG | atdecc::aem::CONTROL_ARRAY_INT32;
    constexpr uint16_t unknown = known | atdecc::aem::CONTROL_VALUE_TYPE_UNKNOWN_FLAG;
    auto const served = [&cmd_handler, &read_body] {
        return run_aem_command(cmd_handler, atdecc::AEM_COMMAND_READ_DESCRIPTOR, read_body).bytes;
    };

    // Nothing said: the descriptor is as the model has it.
    auto const authored = served();
    EXPECT_EQ(u16_at(authored, value_type), known);

    // Not known: the u bit, and nothing else of the descriptor. Saying it again changes nothing.
    EXPECT_TRUE(handler.set_control_values_unknown(0, true));
    EXPECT_FALSE(handler.set_control_values_unknown(0, true));
    auto marked = served();
    EXPECT_EQ(u16_at(marked, value_type), unknown);
    marked[value_type] = authored[value_type];
    EXPECT_TRUE(marked == authored);
    // The value type an entity asks of is the type alone, whatever the bit.
    EXPECT_TRUE(handler.control_value_type(0) == std::optional<uint16_t>{atdecc::aem::CONTROL_ARRAY_INT32});
    // GET_CONTROL carries the values, the ones the control had.
    auto const values = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CONTROL, get_body);
    EXPECT_EQ(values.status, AEM_STATUS_SUCCESS);
    EXPECT_TRUE(items_at(values.bytes, 4) == ARRAY_AUTHORED);

    // Known again: the bit is served clear.
    EXPECT_TRUE(handler.set_control_values_unknown(0, false));
    EXPECT_FALSE(handler.set_control_values_unknown(0, false));
    EXPECT_EQ(u16_at(served(), value_type), known);
    // The model the entity serves from is untouched throughout.
    EXPECT_TRUE(blob == authored_blob);
}

// A model may author the u bit for a control the entity measures: the entity saying the values are known
// serves it clear, where a control it says nothing of keeps what its model has.
TEST(control, an_entity_that_knows_a_controls_values_clears_the_bit_its_model_authors)
{
    auto blob = make_blob_with_array_control(true);
    constexpr size_t authored_type = 20 + 12 + offsetof(DescriptorControl, control_value_type);
    blob[authored_type] |= 0x40;  // the u bit, in the high octet of control_value_type
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    std::array<uint8_t, 8> const read_body{0x00, 0x00, 0x00, 0x00, 0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    constexpr size_t value_type = 4 + offsetof(DescriptorControl, control_value_type);
    constexpr uint16_t known = atdecc::aem::CONTROL_VALUE_TYPE_READONLY_FLAG | atdecc::aem::CONTROL_ARRAY_INT32;
    constexpr uint16_t unknown = known | atdecc::aem::CONTROL_VALUE_TYPE_UNKNOWN_FLAG;

    EXPECT_EQ(u16_at(run_aem_command(cmd_handler, atdecc::AEM_COMMAND_READ_DESCRIPTOR, read_body).bytes, value_type), unknown);
    // The first word of a control is a change in what the entity has said, though the bit is as it was.
    EXPECT_TRUE(handler.set_control_values_unknown(0, false));
    EXPECT_EQ(u16_at(run_aem_command(cmd_handler, atdecc::AEM_COMMAND_READ_DESCRIPTOR, read_body).bytes, value_type), known);
    EXPECT_TRUE(handler.control_value_type(0) == std::optional<uint16_t>{atdecc::aem::CONTROL_ARRAY_INT32});
}

// The units an array's items share are read for an entity that writes a measurement in the control's
// own scale: the code, and the power of ten the numbers on the wire are multiplied by (IEEE
// 1722.1-2021 7.3.3). They sit after the four numbers the items share.
TEST(control, the_units_of_an_array_control_are_read_from_its_descriptor)
{
    auto blob = make_blob_with_array_control(true);
    // The blob's one descriptor follows the 20-octet header and its 12-octet table entry.
    constexpr size_t units = 20 + 12 + DescriptorControl::LENGTH + (4 * 4);
    blob[units] = 0xFF;  // a multiplier of -1: tenths
    blob[units + 1] = atdecc::aem::UNIT_CODE_KELVIN;
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler const handler{*storage_result};

    auto const tenths_of_a_kelvin = std::optional{atdecc::aem::ControlUnits{-1, atdecc::aem::UNIT_CODE_KELVIN}};
    EXPECT_TRUE(handler.control_value_units(0, 0) == tenths_of_a_kelvin);
    EXPECT_TRUE(handler.control_value_units(0, 2) == tenths_of_a_kelvin);  // every item's
    EXPECT_FALSE(handler.control_value_units(1, 0).has_value());           // no such control
}

// An array control's values are its items: GET_CONTROL carries them one after another, as many as the
// descriptor's number_of_values, from the descriptor's own value_details until one is set (IEEE
// 1722.1-2021 7.3.6.2.3). A SET_CONTROL carries as many, and READ_DESCRIPTOR shows what was set where the
// items sit, after the fields they share.
TEST(control, an_array_controls_values_are_its_items)
{
    auto blob = make_blob_with_array_control(false);
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    std::array<uint8_t, 4> const get_body{0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    std::array<uint8_t, 8> const read_body{0x00, 0x00, 0x00, 0x00, 0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    // In a READ_DESCRIPTOR response: 4 octets, the 104 fixed ones, four shared fields, unit and string.
    constexpr size_t details = 4 + DescriptorControl::LENGTH;
    constexpr size_t items = details + (4 * 4) + 4;

    auto const authored = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CONTROL, get_body);
    EXPECT_EQ(authored.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(authored.bytes.size(), size_t{4 + 12});
    EXPECT_TRUE(items_at(authored.bytes, 4) == ARRAY_AUTHORED);
    EXPECT_TRUE(handler.control_value_type(0) == std::optional<uint16_t>{atdecc::aem::CONTROL_ARRAY_INT32});
    EXPECT_FALSE(handler.control_value_type(1).has_value());

    EXPECT_EQ(run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONTROL, set_array_body({1, 2, 3})).status, AEM_STATUS_SUCCESS);
    auto const set = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CONTROL, get_body);
    EXPECT_TRUE(items_at(set.bytes, 4) == (std::array<int32_t, 3>{1, 2, 3}));
    auto const read = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_READ_DESCRIPTOR, read_body);
    EXPECT_EQ(read.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(read.bytes.size(), items + 12);
    EXPECT_TRUE(items_at(read.bytes, items) == (std::array<int32_t, 3>{1, 2, 3}));
    // The fields the items share are still the authored ones.
    EXPECT_EQ(i32_at(read.bytes, details + 0), -60);
    EXPECT_EQ(i32_at(read.bytes, details + 4), 12);
    EXPECT_EQ(i32_at(read.bytes, details + 8), 1);
    EXPECT_EQ(i32_at(read.bytes, details + 12), 0);

    // Fewer values than the control has items, or more, is not a value of it: nothing changes.
    EXPECT_EQ(
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONTROL, set_array_body({4, 5})).status, AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONTROL, set_array_body({4, 5, 6, 7})).status,
        AEM_STATUS_BAD_ARGUMENTS);
    std::array<uint8_t, 12> current{};
    EXPECT_EQ(handler.current_control_values(0, current), size_t{12});
    EXPECT_TRUE(items_at(current, 0) == (std::array<int32_t, 3>{1, 2, 3}));
    // A buffer the items do not fit in gets none of them, and neither does a control that is not there.
    EXPECT_EQ(handler.current_control_values(0, std::span<uint8_t>{current}.first(8)), size_t{0});
    EXPECT_EQ(handler.current_control_values(1, current), size_t{0});
}

// What an entity measured for a read-only array control is taken as many items at a time as the control
// has: before any measurement its current values are the descriptor's, and a measurement of other items
// is the control's value from then on, in GET_CONTROL and in READ_DESCRIPTOR alike.
TEST(control, a_measured_array_is_taken_whole_and_shown_where_the_items_sit)
{
    using Measured = DescriptorStorageHandler::Measured;
    auto blob = make_blob_with_array_control(true);
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    std::array<uint8_t, 12> current{};
    EXPECT_EQ(handler.current_control_values(0, current), size_t{12});
    EXPECT_TRUE(items_at(current, 0) == ARRAY_AUTHORED);

    // The items it has already are no change; other items are one; another number of them is refused.
    EXPECT_TRUE(handler.set_measured_control_values(0, array_items({7, 8, 9})) == Measured::unchanged);
    EXPECT_TRUE(handler.set_measured_control_values(0, array_items({7, 100, 9})) == Measured::changed);
    EXPECT_TRUE(handler.set_measured_control_values(0, array_items({7, 100})) == Measured::refused);
    EXPECT_TRUE(handler.set_measured_control_values(0, array_items({7, 100, 9, 1})) == Measured::refused);
    EXPECT_EQ(handler.current_control_values(0, current), size_t{12});
    EXPECT_TRUE(items_at(current, 0) == (std::array<int32_t, 3>{7, 100, 9}));

    std::array<uint8_t, 8> const read_body{0x00, 0x00, 0x00, 0x00, 0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    auto const read = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_READ_DESCRIPTOR, read_body);
    EXPECT_TRUE(items_at(read.bytes, 4 + DescriptorControl::LENGTH + (4 * 4) + 4) == (std::array<int32_t, 3>{7, 100, 9}));
    // A controller's SET_CONTROL of it is refused, whatever it carries (Table 7-126).
    EXPECT_EQ(
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONTROL, set_array_body({1, 2, 3})).status, AEM_STATUS_NOT_SUPPORTED);
}

// Milan v1.3 5.4.2.18, GET_CONTROL: as IEEE 1722.1-2021 7.4.26.
TEST(control, read_descriptor_serves_the_value_a_set_control_stored)
{
    // 7.4.5: READ_DESCRIPTOR of a CONTROL carries the value in force, like
    // GET_CONTROL does (7.4.26), not the value authored into the blob.
    auto blob = make_blob_with_control();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // The response: configuration_index + reserved (4), then the descriptor; the
    // one value entry starts after the 104 fixed octets, its CURRENT field fifth.
    constexpr size_t entry = 4 + DescriptorControl::LENGTH;
    constexpr size_t current_at = entry + (4 * 4);
    std::array<uint8_t, 8> const read_body{0x00, 0x00, 0x00, 0x00, 0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};

    auto const before = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_READ_DESCRIPTOR, read_body);
    EXPECT_EQ(before.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(before.bytes.size(), entry + 24);
    EXPECT_EQ(i32_at(before.bytes, current_at), CONTROL_AUTHORED_CURRENT);

    std::array<uint8_t, 8> const set_body{0x00, DESCRIPTOR_CONTROL, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05};  // := 5
    EXPECT_EQ(run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONTROL, set_body).status, AEM_STATUS_SUCCESS);

    auto const after = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_READ_DESCRIPTOR, read_body);
    EXPECT_EQ(after.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(after.bytes.size(), entry + 24);
    EXPECT_EQ(i32_at(after.bytes, current_at), 5);
    // The rest of the entry is still the authored one.
    EXPECT_EQ(i32_at(after.bytes, entry + 0), -60);
    EXPECT_EQ(i32_at(after.bytes, entry + 4), 12);
    EXPECT_EQ(i32_at(after.bytes, entry + 8), 1);
    EXPECT_EQ(i32_at(after.bytes, entry + 12), 0);

    // And GET_CONTROL says the same.
    std::array<uint8_t, 4> const get_body{0x00, DESCRIPTOR_CONTROL, 0x00, 0x00};
    auto const get = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CONTROL, get_body);
    EXPECT_EQ(get.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(i32_at(get.bytes, 4), 5);
}

// Milan v1.3 5.4.2.8, GET_STREAM_FORMAT: as IEEE 1722.1-2021 7.4.10, reading back what SET_STREAM_FORMAT set.
TEST(stream_lifecycle, set_stream_format_validates_and_round_trips)
{
    auto blob = make_blob_with_stream_output();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // GET before any SET: the blob's authored current_format.
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response_stream_format(get0.bytes), STREAM_FMT_A);

    // SET to the other authored format succeeds and GET reflects it.
    auto const set_b =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_STREAM_FORMAT, make_stream_format_body(0, STREAM_FMT_B));
    EXPECT_EQ(set_b.status, AEM_STATUS_SUCCESS);
    auto const get_b = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(response_stream_format(get_b.bytes), STREAM_FMT_B);

    // READ_DESCRIPTOR agrees: the served STREAM carries the runtime format.
    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = 0},
        make_span(buf));
    EXPECT_TRUE(n >= DescriptorStream::MINIMUM_LENGTH);
    DescriptorStream parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.current_format.to_uint64(), STREAM_FMT_B);

    // A format the blob does not author is refused and the state keeps FMT_B.
    auto const bad = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_STREAM_FORMAT, make_stream_format_body(0, STREAM_FMT_X));
    EXPECT_EQ(bad.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    auto const still_b = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(response_stream_format(still_b.bytes), STREAM_FMT_B);

    // A missing stream index names the missing descriptor.
    auto const missing =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_STREAM_FORMAT, make_stream_format_body(7, STREAM_FMT_A));
    EXPECT_EQ(missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);

    // A vetoing callback: the status propagates and the format is unchanged.
    handler.set_on_stream_format_changed([](uint16_t, uint16_t, uint64_t) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed =
        run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_STREAM_FORMAT, make_stream_format_body(0, STREAM_FMT_A));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);

    // An accepting callback observes the validated request — the hook where
    // the entity re-configures its serializers.
    static uint64_t seen_format = 0;
    handler.set_on_stream_format_changed([](uint16_t, uint16_t, uint64_t format) -> uint8_t {
        seen_format = format;
        return AEM_STATUS_SUCCESS;
    });
    auto const ok = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_STREAM_FORMAT, make_stream_format_body(0, STREAM_FMT_A));
    EXPECT_EQ(ok.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(seen_format, STREAM_FMT_A);
}

TEST(stream_lifecycle, an_up_to_entry_lets_set_stream_format_name_any_channel_count_it_describes)
{
    auto blob = make_blob_with_stream_output(STREAM_FMT_A_UP_TO_8);
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    for (uint64_t const channels : {1U, 2U, 4U, 6U, 8U}) {
        auto const set = run_aem_command(
            cmd_handler, atdecc::AEM_COMMAND_SET_STREAM_FORMAT, make_stream_format_body(0, stream_fmt_a_of(channels)));
        EXPECT_EQ(set.status, AEM_STATUS_SUCCESS);
        auto const get = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
        EXPECT_EQ(response_stream_format(get.bytes), stream_fmt_a_of(channels));
    }
}

TEST(stream_lifecycle, set_stream_format_refuses_what_an_up_to_entry_does_not_describe)
{
    auto blob = make_blob_with_stream_output(STREAM_FMT_A_UP_TO_8);
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // More channels than the entry names; another sample format; and the
    // entry itself, which is a range and not a format (IEEE 1722-2025 I.2.4:
    // the ut bit is zero in a SET_STREAM_FORMAT).
    for (uint64_t const refused : {stream_fmt_a_of(9), STREAM_FMT_B, STREAM_FMT_A_UP_TO_8}) {
        auto const set = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_STREAM_FORMAT, make_stream_format_body(0, refused));
        EXPECT_EQ(set.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    }
    auto const get = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(response_stream_format(get.bytes), STREAM_FMT_A);
}

TEST(stream_lifecycle, a_format_an_up_to_entry_describes_is_put_in_force_without_the_hook)
{
    auto blob = make_blob_with_stream_output(STREAM_FMT_A_UP_TO_8);
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    DescriptorRef const output{.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = 0};

    // A saved format is restored this way: two channels of the eight the entry goes up to.
    EXPECT_TRUE(handler.stream_format_listed(output, ieee::Eui64{}.from_uint64(stream_fmt_a_of(2))));
    EXPECT_TRUE(handler.set_runtime_stream_format(output, ieee::Eui64{}.from_uint64(stream_fmt_a_of(2))));
    auto const get = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(response_stream_format(get.bytes), stream_fmt_a_of(2));

    // What the entry does not describe is not listed, the entry itself included.
    for (uint64_t const refused : {stream_fmt_a_of(9), STREAM_FMT_B, STREAM_FMT_A_UP_TO_8}) {
        EXPECT_FALSE(handler.stream_format_listed(output, ieee::Eui64{}.from_uint64(refused)));
        EXPECT_FALSE(handler.set_runtime_stream_format(output, ieee::Eui64{}.from_uint64(refused)));
    }
    auto const still = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(response_stream_format(still.bytes), stream_fmt_a_of(2));
}

TEST(stream_lifecycle, a_listed_format_is_put_in_force_without_the_hook)
{
    auto blob = make_blob_with_stream_output();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    size_t hook_calls = 0;
    handler.set_on_stream_format_changed([&hook_calls](uint16_t, uint16_t, uint64_t) -> uint8_t {
        ++hook_calls;
        return AEM_STATUS_SUCCESS;
    });
    DescriptorRef const stream{.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = 0};
    DescriptorRef const missing{.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = 7};

    // The authored current_format and the trailer's formats are listed; nothing else is.
    EXPECT_TRUE(handler.stream_format_listed(stream, ieee::Eui64{}.from_uint64(STREAM_FMT_A)));
    EXPECT_TRUE(handler.stream_format_listed(stream, ieee::Eui64{}.from_uint64(STREAM_FMT_B)));
    EXPECT_FALSE(handler.stream_format_listed(stream, ieee::Eui64{}.from_uint64(STREAM_FMT_X)));
    EXPECT_FALSE(handler.stream_format_listed(missing, ieee::Eui64{}.from_uint64(STREAM_FMT_A)));

    // A listed format is in force for GET_STREAM_FORMAT, the hook not asked.
    EXPECT_TRUE(handler.set_runtime_stream_format(stream, ieee::Eui64{}.from_uint64(STREAM_FMT_B)));
    EXPECT_EQ(hook_calls, size_t{0});
    auto const get_b = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(response_stream_format(get_b.bytes), STREAM_FMT_B);

    // One not listed, or a stream the blob lacks, changes nothing.
    EXPECT_FALSE(handler.set_runtime_stream_format(stream, ieee::Eui64{}.from_uint64(STREAM_FMT_X)));
    EXPECT_FALSE(handler.set_runtime_stream_format(missing, ieee::Eui64{}.from_uint64(STREAM_FMT_A)));
    auto const still_b = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, make_stream_format_body(0));
    EXPECT_EQ(response_stream_format(still_b.bytes), STREAM_FMT_B);
}

TEST(stream_lifecycle, start_stop_streaming_latches_and_gates)
{
    auto blob = make_blob_with_stream_output();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    // Classic: a Milan stream output cannot be stopped (NOT_SUPPORTED).
    cmd_handler.set_profile(AemCommandHandler::Profile::classic);

    // Streams default to streaming.
    EXPECT_TRUE(handler.is_streaming(DESCRIPTOR_STREAM_OUTPUT, 0));

    // STOP latches; a second STOP is an idempotent SUCCESS.
    auto const stop = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_STOP_STREAMING, make_streaming_body(0));
    EXPECT_EQ(stop.status, AEM_STATUS_SUCCESS);
    EXPECT_TRUE(!handler.is_streaming(DESCRIPTOR_STREAM_OUTPUT, 0));
    auto const stop2 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_STOP_STREAMING, make_streaming_body(0));
    EXPECT_EQ(stop2.status, AEM_STATUS_SUCCESS);

    // START restores streaming.
    auto const start = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_START_STREAMING, make_streaming_body(0));
    EXPECT_EQ(start.status, AEM_STATUS_SUCCESS);
    EXPECT_TRUE(handler.is_streaming(DESCRIPTOR_STREAM_OUTPUT, 0));

    // A missing stream index names the missing descriptor.
    auto const missing = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_STOP_STREAMING, make_streaming_body(7));
    EXPECT_EQ(missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);

    // The change callback sees the transition and can veto it — the hook
    // where the data plane gates its transmitter.
    static bool seen_streaming = true;
    handler.set_on_streaming_changed([](uint16_t, uint16_t, bool streaming) -> uint8_t {
        seen_streaming = streaming;
        return AEM_STATUS_SUCCESS;
    });
    auto const stop3 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_STOP_STREAMING, make_streaming_body(0));
    EXPECT_EQ(stop3.status, AEM_STATUS_SUCCESS);
    EXPECT_TRUE(!seen_streaming);
    EXPECT_TRUE(!handler.is_streaming(DESCRIPTOR_STREAM_OUTPUT, 0));

    handler.set_on_streaming_changed([](uint16_t, uint16_t, bool) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_START_STREAMING, make_streaming_body(0));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_TRUE(!handler.is_streaming(DESCRIPTOR_STREAM_OUTPUT, 0));  // still stopped
}

// A SET_SAMPLING_RATE the application's hook refuses leaves the authored rate in force.
TEST(stream_lifecycle, a_refused_sampling_rate_leaves_no_state)
{
    auto blob = make_blob_with_audio_unit();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    handler.set_on_sampling_rate_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_SAMPLING_RATE, make_sampling_rate_body(0, 96000u));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    auto const get = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SAMPLING_RATE, make_sampling_rate_body(0));
    EXPECT_EQ(response_sampling_rate(get.bytes), 48000u);
}

// A SET_SAMPLING_RATE to the rate in force succeeds and has nothing for on_settings_changed to save.
TEST(stream_lifecycle, a_set_sampling_rate_to_the_rate_in_force_is_not_saved)
{
    auto blob = make_blob_with_audio_unit();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    cmd_handler.set_send_response([](Eui48 const&, std::span<uint8_t const>) { return true; });
    int saves = 0;
    cmd_handler.set_on_settings_changed([&saves](uint16_t) { ++saves; });
    auto const set_rate = [&cmd_handler](uint32_t const rate) {
        auto const body = make_sampling_rate_body(0, rate);
        atdecc::AemDu header{};
        header.init_command(
            atdecc::AEM_COMMAND_SET_SAMPLING_RATE, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
        std::vector<uint8_t> packet(atdecc::AemDu::LENGTH + body.size());
        span_store(std::span<uint8_t>{packet}.first(atdecc::AemDu::LENGTH), header);
        std::ranges::copy(body, packet.begin() + atdecc::AemDu::LENGTH);
        (void)cmd_handler.process_packet(Eui48{}, packet, Eui64{});
    };
    set_rate(48000u);  // the authored rate
    EXPECT_EQ(saves, 0);
    set_rate(96000u);
    EXPECT_EQ(saves, 1);
    set_rate(96000u);
    EXPECT_EQ(saves, 1);
}

// Milan v1.3 5.4.2.14, GET_SAMPLING_RATE: for each audio unit, as IEEE 1722.1-2021 7.4.22.
TEST(stream_lifecycle, set_sampling_rate_validates_and_round_trips)
{
    auto blob = make_blob_with_audio_unit();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // GET before any SET: the blob's authored current rate.
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SAMPLING_RATE, make_sampling_rate_body(0));
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response_sampling_rate(get0.bytes), 48000u);

    // SET to the other authored rate succeeds; GET and READ_DESCRIPTOR agree.
    auto const set96 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_SAMPLING_RATE, make_sampling_rate_body(0, 96000u));
    EXPECT_EQ(set96.status, AEM_STATUS_SUCCESS);
    auto const get96 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SAMPLING_RATE, make_sampling_rate_body(0));
    EXPECT_EQ(response_sampling_rate(get96.bytes), 96000u);

    AemEntityModel model{handler};
    std::array<uint8_t, MAX_AEM_DESCRIPTOR_SIZE> buf{};
    auto const n = model.get_descriptor_for_wire(
        DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_AUDIO_UNIT, .descriptor_index = 0}, make_span(buf));
    EXPECT_TRUE(n >= DescriptorAudioUnit::LENGTH);
    DescriptorAudioUnit parsed{};
    span_load_padded(parsed, make_const_span(buf, {.start = 0, .length = n}));
    EXPECT_EQ(parsed.current_sampling_rate.get(), 96000u);

    // A rate the blob does not author is refused; the runtime rate stays.
    auto const bad = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_SAMPLING_RATE, make_sampling_rate_body(0, 44100u));
    EXPECT_EQ(bad.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    auto const still96 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_SAMPLING_RATE, make_sampling_rate_body(0));
    EXPECT_EQ(response_sampling_rate(still96.bytes), 96000u);

    // A missing AUDIO_UNIT names the missing descriptor; a veto propagates.
    auto const missing = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_SAMPLING_RATE, make_sampling_rate_body(7, 48000u));
    EXPECT_EQ(missing.status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
    handler.set_on_sampling_rate_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_SAMPLING_RATE, make_sampling_rate_body(0, 48000u));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(
        *handler.current_sampling_rate(
            DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_AUDIO_UNIT, .descriptor_index = 0}),
        96000u);
}

// ===========================================================================
// SET/GET_CONFIGURATION (kit phase 5c): validated against the ENTITY's
// configurations_count; a real switch needs the application hook (the data
// plane must re-shape); idempotent SETs and GET always succeed.
// ===========================================================================

namespace {

/// Blob with one ENTITY descriptor advertising two configurations.
auto make_blob_with_two_configurations() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr uint32_t desc_size = DescriptorEntity::LENGTH;
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t desc_offset = toc_offset + toc_entry_size;

    std::vector<uint8_t> blob(desc_offset + desc_size, 0);
    store_single_descriptor_container(make_span(blob), DESCRIPTOR_ENTITY, desc_size, desc_offset);

    DescriptorEntity desc{};
    desc.configurations_count = 2;
    span_store(make_span(blob, {.start = desc_offset}), desc);
    return blob;
}

/// SET_CONFIGURATION command body.
auto make_set_configuration_body(uint16_t configuration_index) -> std::vector<uint8_t>
{
    atdecc::aem::AemSetConfigurationPayload const payload{.reserved = 0, .configuration_index = configuration_index};
    std::vector<uint8_t> body(atdecc::aem::AemSetConfigurationPayload::LENGTH, 0);
    span_store(make_span(body), payload);
    return body;
}

/// The configuration_index in a SET/GET_CONFIGURATION response.
auto response_configuration(std::span<uint8_t const> bytes) -> uint16_t
{
    atdecc::aem::AemSetConfigurationPayload payload{};
    span_load(payload, bytes.first(atdecc::aem::AemSetConfigurationPayload::LENGTH));
    return payload.configuration_index.get();
}

}  // namespace

// Milan v1.3 5.4.2.5 and 5.4.2.6, SET_CONFIGURATION and GET_CONFIGURATION: as IEEE 1722.1-2021 7.4.7 and 7.4.8.
TEST(configuration, set_validates_switches_and_round_trips)
{
    auto blob = make_blob_with_two_configurations();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    // GET: configuration 0 by default.
    auto const get0 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CONFIGURATION, {});
    EXPECT_EQ(get0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response_configuration(get0.bytes), uint16_t{0});

    // SET to the current configuration is an idempotent SUCCESS, no hook needed.
    auto const same = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(0));
    EXPECT_EQ(same.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response_configuration(same.bytes), uint16_t{0});

    // A real switch without an application hook is refused: the data plane
    // cannot re-shape, so the entity must not claim the new configuration.
    auto const unhooked = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(1));
    EXPECT_EQ(unhooked.status, atdecc::AEM_STATUS_NOT_SUPPORTED);

    // Out of range is BAD_ARGUMENTS (the ENTITY advertises 2 configurations).
    auto const bad = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(5));
    EXPECT_EQ(bad.status, AEM_STATUS_BAD_ARGUMENTS);

    // With an accepting hook the switch lands and GET reflects it.
    static uint16_t seen_configuration = 0xFFFF;
    cmd_handler.set_on_configuration_changed([](uint16_t configuration) -> uint8_t {
        seen_configuration = configuration;
        return AEM_STATUS_SUCCESS;
    });
    auto const ok = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(1));
    EXPECT_EQ(ok.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(response_configuration(ok.bytes), uint16_t{1});
    EXPECT_EQ(seen_configuration, uint16_t{1});
    auto const get1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CONFIGURATION, {});
    EXPECT_EQ(response_configuration(get1.bytes), uint16_t{1});

    // A vetoing hook keeps the configuration.
    cmd_handler.set_on_configuration_changed([](uint16_t) -> uint8_t { return atdecc::AEM_STATUS_NOT_SUPPORTED; });
    auto const vetoed = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(0));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    auto const still1 = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_GET_CONFIGURATION, {});
    EXPECT_EQ(response_configuration(still1.bytes), uint16_t{1});
}

// IEEE 1722.1-2021 Clause 7.4.7.1: a failed SET_CONFIGURATION answers the configuration in force.
// Milan v1.3 5.4.2.5, SET_CONFIGURATION: as IEEE 1722.1-2021 7.4.7.
TEST(configuration, a_failed_set_answers_the_configuration_in_force)
{
    auto blob = make_blob_with_two_configurations();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};

    auto const unhooked = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(1));
    EXPECT_EQ(unhooked.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(unhooked.bytes.size(), atdecc::aem::AemSetConfigurationPayload::LENGTH);
    EXPECT_EQ(response_configuration(unhooked.bytes), uint16_t{0});
    auto const bad = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(5));
    EXPECT_EQ(bad.status, AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(response_configuration(bad.bytes), uint16_t{0});
    auto const short_set = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, {});
    EXPECT_EQ(short_set.status, AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(short_set.bytes.size(), atdecc::aem::AemSetConfigurationPayload::LENGTH);
    EXPECT_EQ(response_configuration(short_set.bytes), uint16_t{0});
    cmd_handler.set_on_configuration_changed([](uint16_t) -> uint8_t { return atdecc::AEM_STATUS_STREAM_IS_RUNNING; });
    auto const vetoed = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(1));
    EXPECT_EQ(vetoed.status, atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(response_configuration(vetoed.bytes), uint16_t{0});
    EXPECT_EQ(cmd_handler.current_configuration(), uint16_t{0});
}

// IEEE 1722.1-2021 Table 7-141: SET_CONFIGURATION is not deferred, so a hook's IN_PROGRESS, which
// no final response would follow, is a failure answering the configuration in force.
// Milan v1.3 5.4.2.5, SET_CONFIGURATION: as IEEE 1722.1-2021 7.4.7.
TEST(configuration, a_hook_answering_in_progress_is_refused_with_the_configuration_in_force)
{
    auto blob = make_blob_with_two_configurations();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    cmd_handler.set_on_configuration_changed([](uint16_t) -> uint8_t { return atdecc::AEM_STATUS_IN_PROGRESS; });
    auto const deferred = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(1));
    EXPECT_EQ(deferred.status, atdecc::AEM_STATUS_ENTITY_MISBEHAVING);
    EXPECT_EQ(response_configuration(deferred.bytes), uint16_t{0});
    EXPECT_EQ(cmd_handler.current_configuration(), uint16_t{0});
    EXPECT_EQ(cmd_handler.pending_command_count(), size_t{0});
}

// IEEE 1722.1-2021 Clause 7.4.7.1: a SET_CONFIGURATION refused for another controller's lock answers the one in force.
// Milan v1.3 5.4.2.5, SET_CONFIGURATION: not accepted from another controller while the entity is locked.
TEST(configuration, a_set_refused_for_a_lock_answers_the_configuration_in_force)
{
    auto blob = make_blob_with_two_configurations();
    auto storage_result = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage_result.has_value());
    DescriptorStorageHandler handler{*storage_result};
    AemCommandHandler cmd_handler{handler};
    cmd_handler.set_on_configuration_changed([](uint16_t) -> uint8_t { return AEM_STATUS_SUCCESS; });

    atdecc::AemDu lock{};
    lock.init_command(atdecc::AEM_COMMAND_LOCK_ENTITY, atdecc::AemDu::AEM_DATA_LENGTH + atdecc::aem::AemLockEntityPayload::LENGTH);
    lock.controller_entity_id = Eui64{0xC0, 0, 0, 0, 0, 0, 0, 0x0A};
    std::array<uint8_t, atdecc::aem::AemLockEntityPayload::LENGTH> const lock_body{};
    std::array<uint8_t, MAX_AEM_RESPONSE_SIZE> buf{};
    EXPECT_EQ(cmd_handler.handle_command(lock, lock_body, make_span(buf)).status, AEM_STATUS_SUCCESS);

    auto const refused = run_aem_command(cmd_handler, atdecc::AEM_COMMAND_SET_CONFIGURATION, make_set_configuration_body(1));
    EXPECT_EQ(refused.status, atdecc::AEM_STATUS_ENTITY_LOCKED);
    EXPECT_EQ(refused.bytes.size(), atdecc::aem::AemSetConfigurationPayload::LENGTH);
    EXPECT_EQ(response_configuration(refused.bytes), uint16_t{0});
    EXPECT_EQ(cmd_handler.current_configuration(), uint16_t{0});
}

//
// Test Runner
//
// The runtime stream state (a SET_STREAM_FORMAT's format, a STOP_STREAMING) has room for every STREAM_INPUT and
// STREAM_OUTPUT an entity may have (srp_capacity.hpp): each of them takes a SET_STREAM_FORMAT.
TEST(descriptor_storage_handler, every_stream_of_a_full_entity_takes_a_stream_format)
{
    constexpr uint64_t AAF_48K_2CH = 0x0205021800806000ULL;
    AemBlobWriter writer;
    for (uint16_t type : {DESCRIPTOR_STREAM_INPUT, DESCRIPTOR_STREAM_OUTPUT}) {
        for (uint16_t i = 0; i < statusbar::srp::MAX_ENTITY_STREAMS; ++i) {
            DescriptorStream d{.descriptor_type = type, .descriptor_index = i};
            d.current_format = ieee::Eui64{}.from_uint64(AAF_48K_2CH);
            (void)d.push_stream_format(d.current_format);
            auto const octets = make_const_span(d).first(d.wire_size());
            writer.add(0, type, i, std::vector<uint8_t>(octets.begin(), octets.end()));
        }
    }
    auto const blob = writer.write();  // the storage reads it in place
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    if (!storage) {
        return;
    }
    DescriptorStorageHandler handler{*storage};
    std::array<uint8_t, 8> format{};
    span_store(std::span<uint8_t>{format}, ieee::Eui64{}.from_uint64(AAF_48K_2CH));
    size_t taken = 0;
    for (uint16_t type : {DESCRIPTOR_STREAM_INPUT, DESCRIPTOR_STREAM_OUTPUT}) {
        for (uint16_t i = 0; i < statusbar::srp::MAX_ENTITY_STREAMS; ++i) {
            DescriptorId const id{
                .ref = DescriptorRef{.configuration_index = 0, .descriptor_type = type, .descriptor_index = i}, .symbol = 0};
            taken +=
                handler.on_set_descriptor_value(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, id, format) == atdecc::AEM_STATUS_SUCCESS
                ? 1
                : 0;
        }
    }
    EXPECT_EQ(taken, 2 * statusbar::srp::MAX_ENTITY_STREAMS);
}

int statusbar_nanoavb_nanoavb_aem_entity_model_test(int argc, char** argv)
{
    (void)argc;
    (void)argv;
    int result = 0;
    result |= ::statusbar::test::TestRegister::run_section("nanoavb_aem_entity_model_test");
    return result;
}
