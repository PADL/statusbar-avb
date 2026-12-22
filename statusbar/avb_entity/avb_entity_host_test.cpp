// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Tests for AvbEntityHost's symbol-aware construction path: building the host from
// a DescriptorStorageHandler (instead of a parsed EntityModel) and the
// symbol <-> descriptor lookups it then exposes. The legacy parsed-model path
// returns empty/failure from those lookups.

#include "statusbar/avb_entity/avb_entity_host.hpp"

#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_control_types.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_stream_info.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

using statusbar::atdecc::AEM_COMMAND_GET_AVB_INFO;
using statusbar::atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
using statusbar::atdecc::AEM_STATUS_SUCCESS;
using statusbar::atdecc::AemDu;
using statusbar::atdecc::aem::AemAvbInfoPayload;
using statusbar::atdecc::aem::DESCRIPTOR_ENTITY;
using statusbar::atdecc::aem::DescriptorEntity;
using statusbar::atdecc::aem::DescriptorStorage;
using statusbar::avb_entity::AvbEntityHost;
using statusbar::nanoavb::AdpAdvertiserConfig;
using statusbar::nanoavb::DescriptorStorageHandler;
using statusbar::nanoavb::EntityModel;

namespace {

/// Minimal .aem blob: one ENTITY descriptor (config 0, index 0) plus one symbol
/// (0xC0FFEE) bound to it. (Same byte layout as nanoavb's storage tests.)
auto make_entity_blob() -> std::vector<uint8_t>
{
    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr uint32_t symbol_entry_size = 10;
    constexpr uint32_t desc_size = DescriptorEntity::LENGTH;  // 312
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t symbol_offset = toc_offset + toc_entry_size;
    constexpr uint32_t desc_offset = symbol_offset + symbol_entry_size;
    constexpr uint32_t total = desc_offset + desc_size;

    using statusbar::atdecc::aem::DescriptorStorageHeader;
    using statusbar::atdecc::aem::DescriptorStorageSymbolEntry;
    using statusbar::atdecc::aem::DescriptorStorageTocEntry;

    std::vector<uint8_t> blob(total, 0);
    DescriptorStorageHeader const header{
        .magic = DescriptorStorage::MAGIC,
        .toc_count = 1,
        .toc_offset = toc_offset,
        .symbol_count = 1,
        .symbol_offset = symbol_offset};
    statusbar::span_store(statusbar::make_span(blob), header);

    DescriptorStorageTocEntry const toc{
        .descriptor_type = DESCRIPTOR_ENTITY,
        .descriptor_index = 0,
        .configuration_index = 0,
        .length = desc_size,
        .offset = desc_offset};
    statusbar::span_store(statusbar::make_span(blob, {.start = toc_offset}), toc);

    DescriptorStorageSymbolEntry const sym{
        .descriptor_type = DESCRIPTOR_ENTITY, .descriptor_index = 0, .configuration_index = 0, .symbol = 0x00C0FFEE};
    statusbar::span_store(statusbar::make_span(blob, {.start = symbol_offset}), sym);

    // A real DescriptorEntity in the slot.
    DescriptorEntity desc{};
    desc.configurations_count = 1;
    statusbar::span_store(statusbar::make_span(blob, {.start = desc_offset}), desc);
    return blob;
}

/// A symbol-aware host together with the handler it serves through (the host
/// binds the handler, so the handler is declared first and outlives it).
class SymbolAwareHost
{
  public:
    explicit SymbolAwareHost(DescriptorStorage storage)
        : handler_{storage}
        , host_{handler_, AdpAdvertiserConfig{}, 1, 4, 1}
    {}

    auto operator->() noexcept -> AvbEntityHost* { return &host_; }

  private:
    DescriptorStorageHandler handler_;
    AvbEntityHost host_;
};

auto make_host_from_blob(std::vector<uint8_t> const& blob) -> SymbolAwareHost
{
    auto storage = DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    return SymbolAwareHost{*storage};
}

/// Blob with an ENTITY descriptor plus two CONTROL descriptors: index 0 a MUTE,
/// index 1 the standard IDENTIFY — so the identify scan must pass over a
/// non-identify control and land on index 1.
auto make_blob_with_identify_control() -> std::vector<uint8_t>
{
    using statusbar::atdecc::aem::DESCRIPTOR_CONTROL;
    using statusbar::atdecc::aem::DescriptorControl;

    constexpr uint32_t header_size = 20;
    constexpr uint32_t toc_entry_size = 12;
    constexpr uint32_t entity_size = DescriptorEntity::LENGTH;
    constexpr uint32_t control_size = DescriptorControl::LENGTH;
    constexpr uint32_t toc_offset = header_size;
    constexpr uint32_t entity_offset = toc_offset + (3 * toc_entry_size);
    constexpr uint32_t control0_offset = entity_offset + entity_size;
    constexpr uint32_t control1_offset = control0_offset + control_size;
    constexpr uint32_t total = control1_offset + control_size;

    using statusbar::atdecc::aem::DescriptorStorageHeader;
    using statusbar::atdecc::aem::DescriptorStorageTocEntry;

    std::vector<uint8_t> blob(total, 0);
    DescriptorStorageHeader const header{
        .magic = DescriptorStorage::MAGIC,
        .toc_count = 3,
        .toc_offset = toc_offset,
        .symbol_count = 0,
        .symbol_offset = toc_offset};  // no symbols
    statusbar::span_store(statusbar::make_span(blob), header);

    auto put_toc = [&](uint32_t slot, uint16_t type, uint16_t index, uint16_t length, uint32_t offset) {
        DescriptorStorageTocEntry const toc{
            .descriptor_type = type, .descriptor_index = index, .configuration_index = 0, .length = length, .offset = offset};
        statusbar::span_store(statusbar::make_span(blob, {.start = toc_offset + (slot * toc_entry_size)}), toc);
    };
    put_toc(0, DESCRIPTOR_ENTITY, 0, entity_size, entity_offset);
    put_toc(1, DESCRIPTOR_CONTROL, 0, control_size, control0_offset);
    put_toc(2, DESCRIPTOR_CONTROL, 1, control_size, control1_offset);

    DescriptorEntity entity{};
    entity.configurations_count = 1;
    statusbar::span_store(statusbar::make_span(blob, {.start = entity_offset}), entity);

    DescriptorControl mute{};
    mute.descriptor_index = 0;
    mute.control_type = statusbar::atdecc::aem::CONTROL_TYPE_MUTE;
    // A realistic one-value LINEAR_UINT8 control (a default-constructed
    // number_of_values = 0 would make every SET payload size-invalid).
    mute.control_value_type = 0x0001;  // CONTROL_LINEAR_UINT8
    mute.number_of_values = 1;
    // Blob slots hold the 104-byte wire header only; span_copy truncates the
    // 508-byte in-memory struct to the destination range.
    statusbar::span_copy(
        statusbar::make_span(blob, {.start = control0_offset, .length = control_size}), statusbar::make_const_span(mute));

    DescriptorControl identify{};
    identify.descriptor_index = 1;
    identify.control_type = statusbar::atdecc::aem::CONTROL_TYPE_IDENTIFY;
    identify.control_value_type = 0x0001;  // CONTROL_LINEAR_UINT8 (the standard identify shape)
    identify.number_of_values = 1;
    statusbar::span_copy(
        statusbar::make_span(blob, {.start = control1_offset, .length = control_size}), statusbar::make_const_span(identify));
    return blob;
}

}  // namespace

TEST(avb_entity_host_symbol, constructs_symbol_aware_and_resolves_forward)
{
    auto blob = make_entity_blob();
    auto host = make_host_from_blob(blob);

    auto sym = host->symbol_of(DESCRIPTOR_ENTITY, 0);
    EXPECT_TRUE(sym.has_value());
    EXPECT_EQ(*sym, 0x00C0FFEEu);
}

TEST(avb_entity_host_symbol, resolves_reverse)
{
    auto blob = make_entity_blob();
    auto host = make_host_from_blob(blob);

    auto loc = host->descriptor_for_symbol(0x00C0FFEEu);
    EXPECT_TRUE(loc.has_value());
    EXPECT_EQ(static_cast<uint16_t>(loc->descriptor_type), static_cast<uint16_t>(DESCRIPTOR_ENTITY));
    EXPECT_EQ(static_cast<uint16_t>(loc->descriptor_index), 0u);
}

TEST(avb_entity_host_symbol, get_descriptor_returns_blob_bytes)
{
    auto blob = make_entity_blob();
    auto host = make_host_from_blob(blob);

    auto desc = host->get_descriptor(DESCRIPTOR_ENTITY, 0);
    EXPECT_TRUE(desc.has_value());
    EXPECT_EQ(desc->size(), static_cast<size_t>(DescriptorEntity::LENGTH));
}

TEST(avb_entity_host_symbol, unknown_symbol_and_descriptor_fail)
{
    auto blob = make_entity_blob();
    auto host = make_host_from_blob(blob);

    EXPECT_FALSE(host->symbol_of(DESCRIPTOR_ENTITY, 7).has_value());  // no such index
    EXPECT_FALSE(host->descriptor_for_symbol(0x12345678u).has_value());
    EXPECT_FALSE(host->get_descriptor(DESCRIPTOR_ENTITY, 7).has_value());
}

TEST(avb_entity_host_symbol, identify_control_wired_from_blob)
{
    // The host scans configuration 0's CONTROL descriptors for the standard
    // IDENTIFY control_type and mirrors its index into the ADP advertisement.
    auto blob = make_blob_with_identify_control();
    auto host = make_host_from_blob(blob);

    auto const& adpdu = host->components().adp_advertiser.adpdu();
    EXPECT_EQ(static_cast<uint16_t>(adpdu.identify_control_index), 1u);
    EXPECT_TRUE(adpdu.entity_capabilities.has_flag(statusbar::atdecc::entity_capabilities::AEM_IDENTIFY_CONTROL_INDEX_VALID));
}

TEST(avb_entity_host_symbol, no_identify_control_leaves_adp_untouched)
{
    // A blob without an IDENTIFY-typed control must not set the capability.
    auto blob = make_entity_blob();
    auto host = make_host_from_blob(blob);

    auto const& adpdu = host->components().adp_advertiser.adpdu();
    EXPECT_FALSE(adpdu.entity_capabilities.has_flag(statusbar::atdecc::entity_capabilities::AEM_IDENTIFY_CONTROL_INDEX_VALID));
}

// Milan v1.3 5.4.2.18, GET_CONTROL: for the Identify control, as IEEE 1722.1-2021 7.4.26.
TEST(avb_entity_host_symbol, identify_control_value_set_get)
{
    // The storage handler itself accepts SET_CONTROL for the blob's IDENTIFY
    // control and serves the stored value back on GET_CONTROL; since kit
    // phase 4 EVERY blob CONTROL gets the same treatment (generic value
    // store), so the mute control accepts a size-valid SET too.
    auto blob = make_blob_with_identify_control();
    auto storage = DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    DescriptorStorageHandler handler{*storage};

    using statusbar::atdecc::AEM_COMMAND_GET_CONTROL;
    using statusbar::atdecc::AEM_COMMAND_SET_CONTROL;
    using statusbar::atdecc::AEM_STATUS_NOT_IMPLEMENTED;
    using statusbar::atdecc::AEM_STATUS_SUCCESS;
    using statusbar::atdecc::aem::DESCRIPTOR_CONTROL;

    statusbar::nanoavb::DescriptorId const identify{
        .ref = {.configuration_index = 0, .descriptor_type = DESCRIPTOR_CONTROL, .descriptor_index = 1}, .symbol = 0};
    statusbar::nanoavb::DescriptorId const mute{
        .ref = {.configuration_index = 0, .descriptor_type = DESCRIPTOR_CONTROL, .descriptor_index = 0}, .symbol = 0};

    std::array<uint8_t, 1> const on{0xFF};
    EXPECT_EQ(handler.on_set_descriptor_value(AEM_COMMAND_SET_CONTROL, identify, on), AEM_STATUS_SUCCESS);
    EXPECT_EQ(handler.identify_value(), 0xFF);
    std::array<uint8_t, 8> out{};
    EXPECT_EQ(handler.on_get_descriptor_value(AEM_COMMAND_GET_CONTROL, identify, {}, out), 1u);
    EXPECT_EQ(out[0], 0xFF);

    // This blob's controls are their fixed part alone, with no value details to check a value against:
    // any octet is taken. (A model that authors the range is held to it: tone_control's test.)
    std::array<uint8_t, 1> const seven{7};
    EXPECT_EQ(handler.on_set_descriptor_value(AEM_COMMAND_SET_CONTROL, identify, seven), AEM_STATUS_SUCCESS);
    EXPECT_EQ(handler.on_set_descriptor_value(AEM_COMMAND_SET_CONTROL, identify, on), AEM_STATUS_SUCCESS);

    // A values_offset inside the descriptor's fixed part names no value details: the fixed part's own
    // octets are never read as a minimum and a maximum (the mute control's would allow 0 to 26).
    auto const mute_blob = storage->get_descriptor(0, DESCRIPTOR_CONTROL, 0);
    EXPECT_TRUE(mute_blob.has_value());
    auto const values_offset_at =
        static_cast<size_t>(mute_blob->data() - blob.data()) + offsetof(statusbar::atdecc::aem::DescriptorControl, values_offset);
    statusbar::span_store(statusbar::make_span(blob, {.start = values_offset_at, .length = 2}), statusbar::atdecc::doublet_t{0});

    // Kit phase 4: the generic CONTROL built-in accepts the (size-valid) mute
    // value and serves it back — a JSON-authored control no longer answers
    // NOT_IMPLEMENTED with zero per-entity code.
    EXPECT_EQ(handler.on_set_descriptor_value(AEM_COMMAND_SET_CONTROL, mute, on), AEM_STATUS_SUCCESS);
    std::array<uint8_t, 8> mute_out{};
    EXPECT_EQ(handler.on_get_descriptor_value(AEM_COMMAND_GET_CONTROL, mute, {}, mute_out), 1u);
    EXPECT_EQ(mute_out[0], 0xFF);
}

TEST(avb_entity_host_symbol, local_identify_trigger)
{
    // The host-level GPIO/front-panel path: with an identify control in the
    // blob, set_local_identify applies the value through the storage handler
    // and reports success; without one it reports failure.
    auto blob = make_blob_with_identify_control();
    auto host = make_host_from_blob(blob);
    EXPECT_TRUE(host->set_local_identify(true));
    EXPECT_TRUE(host->set_local_identify(false));

    auto plain = make_entity_blob();
    auto no_identify = make_host_from_blob(plain);
    EXPECT_FALSE(no_identify->set_local_identify(true));
}

TEST(avb_entity_host_symbol, legacy_parsed_model_path_has_no_storage)
{
    // The legacy (EntityModel) ctor leaves the host with no backing blob, so the
    // symbol lookups return empty/failure.
    AvbEntityHost host{EntityModel{}, AdpAdvertiserConfig{}, 1, 4, 1};
    EXPECT_EQ(host.descriptor_storage(), nullptr);
    EXPECT_FALSE(host.symbol_of(DESCRIPTOR_ENTITY, 0).has_value());
    EXPECT_FALSE(host.descriptor_for_symbol(0x00C0FFEEu).has_value());
}

//
// Live gPTP state: AVB_INTERFACE runtime fields and GET_AVB_INFO
//

namespace {

/// ENTITY + CONFIGURATION + one AVB_INTERFACE of @p priority1, through the blob writer.
auto make_interface_blob(uint8_t const priority1 = 248) -> std::vector<uint8_t>
{
    using statusbar::atdecc::aem::DESCRIPTOR_AVB_INTERFACE;
    using statusbar::atdecc::aem::DESCRIPTOR_CONFIGURATION;
    using statusbar::atdecc::aem::DescriptorAvbInterface;
    using statusbar::atdecc::aem::DescriptorConfiguration;
    statusbar::nanoavb::AemBlobWriter w;
    DescriptorEntity entity{};
    entity.configurations_count = 1;
    w.add(0, DESCRIPTOR_ENTITY, 0, statusbar::make_const_span(entity));
    DescriptorConfiguration config{};
    w.add(0, DESCRIPTOR_CONFIGURATION, 0, statusbar::make_const_span(config));
    DescriptorAvbInterface iface{};
    iface.priority1 = priority1;
    iface.priority2 = 248;
    iface.clock_identity = statusbar::ieee::Eui64{0x70, 0xB3, 0xD5, 0xFF, 0xFE, 0xED, 0x00, 0x01};
    w.add(0, DESCRIPTOR_AVB_INTERFACE, 0, statusbar::make_const_span(iface));
    return w.write();
}

}  // namespace

TEST(avb_entity_host_avb_info, storage_handler_reflects_runtime_interface_fields)
{
    using statusbar::atdecc::aem::DESCRIPTOR_AVB_INTERFACE;
    using statusbar::atdecc::aem::DescriptorAvbInterface;
    using statusbar::nanoavb::AvbInterfaceRuntime;
    using statusbar::nanoavb::DescriptorId;
    using statusbar::nanoavb::DescriptorRef;
    auto const blob = make_interface_blob();
    auto storage = DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    DescriptorStorageHandler handler{*storage};
    DescriptorId const id{
        .ref = DescriptorRef{.configuration_index = 0, .descriptor_type = DESCRIPTOR_AVB_INTERFACE, .descriptor_index = 0}};

    DescriptorAvbInterface desc{};
    EXPECT_TRUE(handler.on_get_avb_interface(id, desc));
    EXPECT_EQ(static_cast<uint8_t>(desc.priority1), 248);  // authored

    AvbInterfaceRuntime rt{};
    rt.identity_valid = true;
    rt.mac_address = statusbar::ieee::Eui48{0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    rt.clock_identity = statusbar::ieee::Eui64{0x02, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55};
    rt.port_number = 1;
    rt.gptp_valid = true;
    rt.priority1 = 128;
    rt.priority2 = 200;
    rt.domain_number = 3;
    rt.log_sync_interval = -3;
    handler.set_avb_interface_runtime(0, rt);

    EXPECT_TRUE(handler.on_get_avb_interface(id, desc));
    EXPECT_EQ(desc.mac_address, rt.mac_address);
    EXPECT_EQ(desc.clock_identity, rt.clock_identity);
    EXPECT_EQ(desc.port_number.get(), 1);
    EXPECT_EQ(static_cast<uint8_t>(desc.priority1), 128);
    EXPECT_EQ(static_cast<uint8_t>(desc.priority2), 200);
    EXPECT_EQ(static_cast<uint8_t>(desc.domain_number), 3);
    EXPECT_EQ(static_cast<int8_t>(static_cast<uint8_t>(desc.log_sync_interval)), -3);

    // Identity-only update leaves the gPTP group as it was.
    AvbInterfaceRuntime identity_only{};
    identity_only.identity_valid = true;
    identity_only.mac_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 0x01};
    handler.set_avb_interface_runtime(0, identity_only);
    EXPECT_TRUE(handler.on_get_avb_interface(id, desc));
    EXPECT_EQ(desc.mac_address, identity_only.mac_address);
    EXPECT_EQ(static_cast<uint8_t>(desc.priority1), 248);  // back to authored: the gPTP group is not valid now
}

// Milan v1.3 5.4.2.23, GET_AVB_INFO: as IEEE 1722.1-2021 7.4.40.
TEST(avb_entity_host_avb_info, host_answers_get_avb_info_from_observed_state)
{
    using namespace statusbar::atdecc::aem::avb_info_flags;
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    // Before the control plane is up: link down, no grandmaster observed.
    auto info = host->avb_info(0);
    EXPECT_TRUE((info.flags & GPTP_ENABLED) != 0);
    EXPECT_TRUE((info.flags & AVTP_DOWN_VALID) != 0);
    EXPECT_TRUE((info.flags & AVTP_DOWN) != 0);
    EXPECT_TRUE((info.flags & AS_CAPABLE) == 0);
    EXPECT_EQ(info.gptp_grandmaster_id, statusbar::ieee::Eui64{});
    EXPECT_EQ(info.propagation_delay, 0U);
    EXPECT_FALSE(host->mirror_target().has_value());

    host->set_propagation_delay_ns(1234);
    EXPECT_EQ(host->avb_info(0).propagation_delay, 1234U);

    // The AEM handler serves GET_AVB_INFO through the host's provider.
    std::array<uint8_t, 4> const request{0x00, 0x09, 0x00, 0x00};  // AVB_INTERFACE 0
    AemDu header{};
    header.init_command(AEM_COMMAND_GET_AVB_INFO, AemDu::AEM_DATA_LENGTH + 4);
    std::array<uint8_t, 256> out{};
    auto const r = host->components().aem_handler.handle_command(header, request, out);
    EXPECT_EQ(r.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(r.size, AemAvbInfoPayload::LENGTH);
    AemAvbInfoPayload payload{};
    statusbar::span_load(payload, std::span<uint8_t const>{out}.first(AemAvbInfoPayload::LENGTH));
    EXPECT_EQ(payload.propagation_delay.get(), 1234U);
    EXPECT_TRUE(payload.is_avtp_down());

    // An index the model does not author is NO_SUCH_DESCRIPTOR.
    std::array<uint8_t, 4> const other{0x00, 0x09, 0x00, 0x05};
    EXPECT_EQ(host->components().aem_handler.handle_command(header, other, out).status, AEM_STATUS_NO_SUCH_DESCRIPTOR);
}

TEST(avb_entity_host_avb_info, adp_advertises_again_for_a_new_grandmaster_not_a_moved_propagation_delay)
{
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    auto& adp = host->components().adp_advertiser;
    int available = 0;
    adp.set_callbacks({.send_adpdu = [&available](statusbar::atdecc::AdpDu const& adpdu) {
        available += adpdu.is_entity_available() ? 1 : 0;
        return true;
    }});
    EXPECT_TRUE(adp.start(statusbar::sm::TimePoint{}).has_value());
    int const at_start = available;

    host->set_propagation_delay_ns(1234);  // GET_AVB_INFO changes, ADP carries nothing of it
    host->set_propagation_delay_ns(5678);
    EXPECT_EQ(available, at_start);

    statusbar::gptp::ClockIdentity const gm{statusbar::ieee::Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55}};
    host->notify_grandmaster_changed(gm);
    EXPECT_EQ(available, at_start + 1);
    EXPECT_EQ(adp.adpdu().gptp_grandmaster_id, gm);
    host->set_propagation_delay_ns(910);  // under the new grandmaster too
    EXPECT_EQ(available, at_start + 1);
}

TEST(avb_entity_host_as_path, the_path_ends_with_this_entitys_clock_unless_it_is_the_grandmaster)
{
    using statusbar::avb_entity::compose_as_path;
    using statusbar::ieee::Eui64;
    Eui64 const gm{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55};
    Eui64 const self{0x70, 0xB3, 0xD5, 0xFF, 0xFE, 0xED, 0x00, 0x01};
    statusbar::nanoavb::AsPath trace{};
    EXPECT_TRUE(compose_as_path(trace, self).empty());  // no grandmaster: no path
    trace.push_back(gm);
    EXPECT_TRUE(std::ranges::equal(compose_as_path(trace, self), std::array{gm, self}));
    EXPECT_TRUE(std::ranges::equal(compose_as_path(trace, std::nullopt), std::array{gm}));
    statusbar::nanoavb::AsPath own{};
    own.push_back(self);  // this system is the grandmaster
    EXPECT_TRUE(std::ranges::equal(compose_as_path(own, self), std::array{self}));
}

// Milan v1.3 5.4.2.24, GET_AS_PATH: as IEEE 1722.1-2021 7.4.41.
TEST(avb_entity_host_as_path, the_host_answers_get_as_path_for_the_interfaces_the_model_authors)
{
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    // Before the control plane is up no Announce has been seen: an empty path.
    statusbar::nanoavb::AsPath path{};
    path.push_back(statusbar::ieee::Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55});
    EXPECT_TRUE(host->as_path(0, path));
    EXPECT_TRUE(path.empty());
    EXPECT_FALSE(host->as_path(5, path));

    // The AEM handler serves GET_AS_PATH through the host.
    std::array<uint8_t, 4> const request{0x00, 0x00, 0x00, 0x00};  // AVB_INTERFACE 0
    AemDu header{};
    header.init_command(statusbar::atdecc::AEM_COMMAND_GET_AS_PATH, AemDu::AEM_DATA_LENGTH + 4);
    std::array<uint8_t, 256> out{};
    auto const r = host->components().aem_handler.handle_command(header, request, out);
    EXPECT_EQ(r.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(r.size, statusbar::atdecc::aem::AemAsPathResponseHeader::LENGTH);
    std::array<uint8_t, 4> const other{0x00, 0x05, 0x00, 0x00};
    EXPECT_EQ(host->components().aem_handler.handle_command(header, other, out).status, AEM_STATUS_NO_SUCH_DESCRIPTOR);
}

TEST(avb_entity_host_stream_info, stopped_talker_reports_streaming_wait)
{
    // IEEE 1722.1-2021 Table 7-145: a stream "stopped with STOP_STREAMING
    // command" is reported as STREAMING_WAIT; a streaming one is not.
    using namespace statusbar::avb_entity;
    namespace stream_info_flags = statusbar::atdecc::aem::stream_info_flags;
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    auto& talker = host->components().acmp_talker;
    statusbar::ieee::Eui64 const stream_id{0x70, 0xB3, 0xD5, 0xED, 0xC4, 0x00, 0x00, 0x01};
    statusbar::ieee::Eui48 const dest{0x91, 0xE0, 0xF0, 0x00, 0xFE, 0x01};
    EXPECT_TRUE(talker.get_stream(0) != nullptr);
    AvbEntityHost const& h = *host.operator->();
    (void)talker.configure_stream(0, stream_id, dest);

    statusbar::atdecc::aem::AemStreamInfoPayload streaming{};
    EXPECT_TRUE(fill_talker_stream_info(h, 0, 2'000'000, /*stopped=*/false, streaming));
    EXPECT_TRUE((streaming.flags.get() & stream_info_flags::STREAMING_WAIT) == 0);
    EXPECT_TRUE((streaming.flags.get() & stream_info_flags::STREAM_ID_VALID) != 0);
    EXPECT_EQ(streaming.stream_id, stream_id);

    statusbar::atdecc::aem::AemStreamInfoPayload stopped{};
    EXPECT_TRUE(fill_talker_stream_info(h, 0, 2'000'000, /*stopped=*/true, stopped));
    EXPECT_TRUE((stopped.flags.get() & stream_info_flags::STREAMING_WAIT) != 0);
    EXPECT_EQ(stopped.stream_id, stream_id);

    // An index the talker does not have is declined either way.
    statusbar::atdecc::aem::AemStreamInfoPayload none{};
    EXPECT_FALSE(fill_talker_stream_info(h, 200, 2'000'000, true, none));

    // Milan v1.3 Table 5.9: an output that declares a Talker Failed reports its Failure Code
    // with MSRP_FAILURE_VALID; one that declares a Talker Advertise reports neither.
    for (uint8_t const failure_code : {uint8_t{0}, uint8_t{7}}) {
        statusbar::atdecc::aem::AemStreamInfoPayload milan{};
        std::optional<MilanSourceStreamInfo> const source{MilanSourceStreamInfo{.declared = true, .failure_code = failure_code}};
        EXPECT_TRUE(fill_talker_stream_info(h, 0, 2'000'000, false, source, milan));
        EXPECT_EQ(milan.msrp_failure_code.get(), failure_code);
        EXPECT_EQ((milan.flags.get() & stream_info_flags::MSRP_FAILURE_VALID) != 0, failure_code != 0);
    }

    // IEEE 1722.1-2021 Table 7-158: FRAMES_TX is STREAM_OUTPUT counter bit 7.
    EXPECT_EQ(stream_output_frames_tx_bit, 7U);
}

// A stack that tells an interface's facts (tell_gptp) tells the handlers a restart of the control plane made: the
// grandmaster it names after the restart is in force, not left to the Announces.
TEST(avb_entity_host_gptp, a_restarted_control_plane_follows_its_told_stack_again)
{
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    statusbar::itc::StopToken stop{};
    statusbar::net::MessageReactor reactor{stop, statusbar::net::monotonic_ns, 0};
    statusbar::gptp::ClockIdentity const gm{0x0011'22FF'FE33'4455ULL};
    statusbar::nanoavb::FollowedGrandmaster const told{.identity = gm};
    for (int start = 0; start < 2; ++start) {
        EXPECT_TRUE(host->start_control_plane(reactor, "host-told-restart0", statusbar::sm::TimePoint{}).has_value());
        host->tell_gptp(0, 0, told, {}, std::nullopt);
        auto const& announces = host->net_handlers()->gptp_handler();
        EXPECT_TRUE(announces.grandmaster_source() == statusbar::nanoavb::GrandmasterSource::followed);
        EXPECT_TRUE(announces.grandmaster_identity() == gm);
        EXPECT_TRUE(host->stop_control_plane(statusbar::sm::TimePoint{}).has_value());
    }
}

// GET_AVB_INFO's AS_CAPABLE (IEEE 1722.1-2021 Clause 7.4.40.2) follows the gPTP stack's port asCapable once
// reported, whatever the entity's own gPTP lock.
TEST(avb_entity_host_avb_info, as_capable_follows_the_gptp_stack_s_port)
{
    using statusbar::atdecc::aem::avb_info_flags::AS_CAPABLE;
    using TimePoint = statusbar::sm::TimePoint;
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    host->on_link_up(TimePoint{});
    EXPECT_TRUE((host->avb_info(0).flags & AS_CAPABLE) == 0);  // the entity has no gPTP lock
    host->notify_port_as_capable(true);
    EXPECT_TRUE((host->avb_info(0).flags & AS_CAPABLE) != 0);
    host->notify_port_as_capable(false);
    EXPECT_TRUE((host->avb_info(0).flags & AS_CAPABLE) == 0);
    host->notify_port_as_capable(true);
    host->on_link_down(TimePoint{});  // a link that is down is never asCapable
    EXPECT_TRUE((host->avb_info(0).flags & AS_CAPABLE) == 0);
    host->on_link_up(TimePoint{});
    host->notify_port_as_capable(std::nullopt);  // ptp4l gone: the entity's own state again
    EXPECT_TRUE((host->avb_info(0).flags & AS_CAPABLE) == 0);
}

namespace {

/// The clock of the PTP instance a gPTP stack runs beside the entity: a boundary clock's, not this NIC's.
auto const STACK_CLOCK = statusbar::ieee::Eui64{}.from_uint64(0x001B'21FF'FE00'0001ULL);

/// A host built from @p blob whose control plane runs on no interface, a gPTP stack telling it its facts
/// (AvbEntityHost::tell_gptp), from its start when @p from_start.
struct ToldHost
{
    explicit ToldHost(std::vector<uint8_t> const& blob, bool const from_start = true)
        : host{make_host_from_blob(blob)}
    {
        if (from_start) {
            host->tell_gptp_from_start();
        }
        started = host->start_control_plane(reactor, "host-told-test0", statusbar::sm::TimePoint{}).has_value();
    }
    ToldHost(ToldHost const&) = delete;
    auto operator=(ToldHost const&) -> ToldHost& = delete;
    ToldHost(ToldHost&&) = delete;
    auto operator=(ToldHost&&) -> ToldHost& = delete;
    ~ToldHost() { (void)host->stop_control_plane(statusbar::sm::TimePoint{}); }

    /// The stack names @p grandmaster (none when unset): STACK_CLOCK's own when it is that clock.
    void report(statusbar::ieee::Eui64 const& grandmaster = {})
    {
        statusbar::nanoavb::FollowedGrandmaster const followed{.identity = statusbar::gptp::ClockIdentity{grandmaster}};
        host->tell_gptp(0, 0, followed, {}, statusbar::avb_entity::GptpInstance{.clock_identity = STACK_CLOCK});
    }

    statusbar::itc::StopToken stop{};
    statusbar::net::MessageReactor reactor{stop, statusbar::net::monotonic_ns, 0};
    SymbolAwareHost host;
    bool started{false};
};

}  // namespace

// AVTP tu follows the gPTP stack's grandmaster (IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Annex B.1.1): none yet and
// none named a loss (told once), the first named, another or one after none a change, a repeat unchanged, and the
// stack's own clock (a boundary clock's, not this NIC's) its own transition; the Announces tell nothing then.
TEST(avb_entity_host_counters, a_told_stack_notifies_its_grandmaster_transitions)
{
    using statusbar::avb_entity::GrandmasterTransition;
    std::vector<GrandmasterTransition> told;
    auto const blob = make_interface_blob(248);
    ToldHost t{blob};
    EXPECT_TRUE(t.started);
    t.host->set_on_grandmaster_transition([&told](GrandmasterTransition const transition) { told.push_back(transition); });
    auto const gm_a = statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL);
    auto const gm_b = statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'6677ULL);
    t.report(gm_a);
    t.report(gm_a);
    t.report(gm_b);
    t.report();
    t.report();
    t.report(gm_b);
    t.report(STACK_CLOCK);
    EXPECT_TRUE(t.host->own_grandmaster_in_force());
    t.report(STACK_CLOCK);
    t.report(gm_a);
    EXPECT_FALSE(t.host->own_grandmaster_in_force());
    t.host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'8899ULL});
    t.host->notify_grandmaster_lost();
    using enum GrandmasterTransition;
    std::vector<GrandmasterTransition> const expected{changed, unchanged, changed, lost, changed, own, unchanged, changed};
    EXPECT_TRUE(told == expected);
}

// A grandmaster-capable entity whose Announces time out is its own grandmaster in force (Milan v1.3 Section
// 4.2.6.2.1), which keeps its AVTP tu clear after the usual window; one with priority1 255 is not, so tu stays set.
TEST(avb_entity_host_counters, an_announce_timeout_makes_a_capable_entity_its_own_grandmaster)
{
    statusbar::gptp::ClockIdentity const gm_a{0x0011'22FF'FE33'4455ULL};
    auto const capable_blob = make_interface_blob(248);
    auto capable = make_host_from_blob(capable_blob);
    capable->notify_grandmaster_changed(gm_a);
    EXPECT_FALSE(capable->own_grandmaster_in_force());
    capable->notify_grandmaster_lost();
    EXPECT_TRUE(capable->own_grandmaster_in_force());
    capable->notify_grandmaster_changed(gm_a);
    EXPECT_FALSE(capable->own_grandmaster_in_force());

    auto const incapable_blob = make_interface_blob(255);
    auto incapable = make_host_from_blob(incapable_blob);
    incapable->notify_grandmaster_changed(gm_a);
    incapable->notify_grandmaster_lost();
    EXPECT_FALSE(incapable->own_grandmaster_in_force());
}

// GET_AVB_INFO's gptp_grandmaster_id is ADP's (IEEE 1722.1-2021 Clauses 6.2.2.16, 7.4.40.2): the grandmaster in
// force, through an Announce, a loss, a gPTP stack telling it from a start (tell_gptp_from_start) and an Announce after.
TEST(avb_entity_host_avb_info, get_avb_info_names_the_grandmaster_adp_names)
{
    auto const blob = make_interface_blob(248);
    ToldHost t{blob, false};
    auto& host = t.host;
    auto& adp = host->components().adp_advertiser;
    auto const same = [&] {
        return host->avb_info(0).gptp_grandmaster_id.to_uint64() == adp.adpdu().gptp_grandmaster_id.to_uint64();
    };
    statusbar::gptp::ClockIdentity const gm_a{0x0011'22FF'FE33'4455ULL};
    host->notify_grandmaster_changed(gm_a);
    EXPECT_EQ(host->avb_info(0).gptp_grandmaster_id.to_uint64(), gm_a.get());
    EXPECT_TRUE(same());
    host->notify_grandmaster_lost();
    EXPECT_TRUE(same());
    auto const gm_b = statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'6677ULL);
    host->tell_gptp_from_start();  // a restart told by the stack from its start
    EXPECT_TRUE(host->stop_control_plane(statusbar::sm::TimePoint{}).has_value());
    EXPECT_TRUE(host->start_control_plane(t.reactor, "host-told-test0", statusbar::sm::TimePoint{}).has_value());
    t.report(gm_b);
    EXPECT_EQ(host->avb_info(0).gptp_grandmaster_id, gm_b);
    EXPECT_TRUE(same());
    host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'8899ULL});
    EXPECT_EQ(host->avb_info(0).gptp_grandmaster_id, gm_b);
    EXPECT_TRUE(same());
}

namespace {

/// GET_AVB_INFO's and ADP's gptp_grandmaster_id, which must be the same.
auto named_grandmaster(SymbolAwareHost& host) -> uint64_t
{
    auto const reported = host->avb_info(0).gptp_grandmaster_id.to_uint64();
    EXPECT_EQ(host->components().adp_advertiser.adpdu().gptp_grandmaster_id.to_uint64(), reported);
    return reported;
}

constexpr uint64_t OWN_CLOCK = 0x70B3'D5FF'FEED'0001ULL;  // make_interface_blob's clock_identity

}  // namespace

// Milan v1.3 Section 4.2.6.2.1: with nothing announced, as after a restart with no peer, a
// grandmaster-capable entity is its own grandmaster, and GET_AVB_INFO and ADP name its clock.
TEST(avb_entity_host_avb_info, an_entity_with_nothing_announced_names_its_own_clock)
{
    auto const blob = make_interface_blob(248);
    auto host = make_host_from_blob(blob);
    host->on_link_up(statusbar::sm::TimePoint{});
    EXPECT_EQ(named_grandmaster(host), OWN_CLOCK);
    host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL});
    EXPECT_EQ(named_grandmaster(host), uint64_t{0x0011'22FF'FE33'4455ULL});
    host->notify_grandmaster_lost();
    EXPECT_EQ(named_grandmaster(host), OWN_CLOCK);
}

// An entity that cannot be grandmaster (priority1 255) names none once its grandmaster is lost.
TEST(avb_entity_host_avb_info, an_entity_that_cannot_be_grandmaster_names_none_after_a_loss)
{
    auto const blob = make_interface_blob(255);
    auto host = make_host_from_blob(blob);
    host->on_link_up(statusbar::sm::TimePoint{});
    EXPECT_EQ(named_grandmaster(host), uint64_t{0});
    host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL});
    EXPECT_EQ(named_grandmaster(host), uint64_t{0x0011'22FF'FE33'4455ULL});
    host->notify_grandmaster_lost();
    EXPECT_EQ(named_grandmaster(host), uint64_t{0});
}

// A clientOnly gPTP stack following no grandmaster names none, whatever the Announces say; its
// parent data set's grandmaster once it reports one.
TEST(avb_entity_host_avb_info, a_parent_data_set_naming_none_names_none)
{
    auto const blob = make_interface_blob(248);
    ToldHost t{blob};
    t.host->on_link_up(statusbar::sm::TimePoint{});
    t.host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL});
    t.report();
    EXPECT_EQ(named_grandmaster(t.host), uint64_t{0});
    t.host->notify_grandmaster_lost();
    EXPECT_EQ(named_grandmaster(t.host), uint64_t{0});
    t.report(statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'6677ULL));
    EXPECT_EQ(named_grandmaster(t.host), uint64_t{0x0011'22FF'FE33'6677ULL});
}

// The parent data set naming no grandmaster after A (a clientOnly gPTP stack that lost it): GET_AVB_INFO and
// ADP name none until it names one again.
TEST(avb_entity_host_grandmaster, a_parent_data_set_losing_its_grandmaster_names_none)
{
    auto const blob = make_interface_blob(248);
    ToldHost t{blob};
    t.host->on_link_up(statusbar::sm::TimePoint{});
    auto const gm_a = statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL);
    auto const gm_b = statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'6677ULL);
    t.report(gm_a);
    EXPECT_EQ(named_grandmaster(t.host), gm_a.to_uint64());
    EXPECT_TRUE(t.host->gptp_locked());
    t.report();
    EXPECT_EQ(named_grandmaster(t.host), uint64_t{0});
    EXPECT_FALSE(t.host->gptp_locked());
    t.report(gm_a);
    EXPECT_EQ(named_grandmaster(t.host), gm_a.to_uint64());
    t.report();
    EXPECT_EQ(named_grandmaster(t.host), uint64_t{0});
    t.report(gm_b);
    EXPECT_EQ(named_grandmaster(t.host), gm_b.to_uint64());
}

// An interface told from its start (tell_gptp_from_start) names none until its stack names one: the Announces'
// grandmasters found or lost (the local ptp4l's own among them) change nothing, and the Announce handler follows
// the stack's grandmaster from the start, across a restart too.
TEST(avb_entity_host_grandmaster, a_stack_told_from_the_start_stands_over_the_announces)
{
    auto const blob = make_interface_blob(248);
    ToldHost t{blob};
    auto& host = t.host;
    host->on_link_up(statusbar::sm::TimePoint{});
    using statusbar::nanoavb::GrandmasterSource;
    EXPECT_TRUE(host->net_handlers()->gptp_handler().grandmaster_source() == GrandmasterSource::followed);
    host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x70B3'D5FF'FEED'0001ULL});  // ptp4l's own Announces
    host->notify_grandmaster_lost();
    host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'6677ULL});
    EXPECT_EQ(named_grandmaster(host), uint64_t{0});  // the stack has named none yet
    t.report(statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL));
    EXPECT_EQ(named_grandmaster(host), uint64_t{0x0011'22FF'FE33'4455ULL});
    EXPECT_TRUE(host->gptp_locked());

    // A restart: the stack's again from the start, none in force and unlocked until it names one.
    EXPECT_TRUE(host->stop_control_plane(statusbar::sm::TimePoint{}).has_value());
    EXPECT_TRUE(host->start_control_plane(t.reactor, "host-told-test0", statusbar::sm::TimePoint{}).has_value());
    host->on_link_up(statusbar::sm::TimePoint{});
    EXPECT_TRUE(host->net_handlers()->gptp_handler().grandmaster_source() == GrandmasterSource::followed);
    EXPECT_EQ(named_grandmaster(host), uint64_t{0});
    EXPECT_FALSE(host->gptp_locked());
    host->notify_grandmaster_changed(statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'6677ULL});
    EXPECT_EQ(named_grandmaster(host), uint64_t{0});
    t.report(statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL));
    EXPECT_EQ(named_grandmaster(host), uint64_t{0x0011'22FF'FE33'4455ULL});
    EXPECT_TRUE(host->gptp_locked());
}

#if STATUSBAR_HAS_DEPRECATED_API()
// The start that is told no time starts the control plane at the epoch.
TEST(avb_entity_host_start, a_start_told_no_time_is_at_the_epoch)
{
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    statusbar::itc::StopToken stop{};
    statusbar::net::MessageReactor reactor{stop, statusbar::net::monotonic_ns, 0};
    STATUSBAR_ALLOW_DEPRECATED_BEGIN
    EXPECT_TRUE(host->start_control_plane(reactor, "host-no-time0").has_value());
    STATUSBAR_ALLOW_DEPRECATED_END
    EXPECT_TRUE(host->last_told() == statusbar::sm::TimePoint{});
    EXPECT_TRUE(host->stop_control_plane(statusbar::sm::TimePoint{}).has_value());
}
#endif

// The time between polls of a mirrored entity is told as the length of time it is, or as a count.
TEST(avb_entity_host_mirror, the_poll_interval_is_taken_as_a_length_of_time_or_a_count)
{
    constexpr statusbar::ieee::Eui64 TARGET{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x10, 0x09};
    constexpr statusbar::ieee::Eui64 CONTROLLER{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x20, 0x01};
    auto const blob = make_interface_blob();
    auto host = make_host_from_blob(blob);
    EXPECT_FALSE(host->mirror_poll_interval().has_value());

    host->mirror_avb_info_from(TARGET, CONTROLLER, std::chrono::seconds{2});
    EXPECT_TRUE(host->mirror_target() == TARGET);
    EXPECT_TRUE(host->mirror_poll_interval() == statusbar::realtime::Nanoseconds{2'000'000'000});

    host->mirror_avb_info_from(TARGET, CONTROLLER, int64_t{750'000'000});
    EXPECT_TRUE(host->mirror_poll_interval() == statusbar::realtime::Nanoseconds{750'000'000});

    host->mirror_avb_info_from(TARGET, CONTROLLER);  // five seconds unless told
    EXPECT_TRUE(host->mirror_poll_interval() == statusbar::realtime::Nanoseconds{5'000'000'000});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_host_test)
