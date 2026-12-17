// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Milan v1.3 5.4.2.10.1, Table 5.8: GET_STREAM_INFO of a stream input, as its sink's state decides it.

#include "statusbar/avb_entity/avb_entity_stream_info.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>

using namespace statusbar;
using namespace statusbar::avb_entity;
using atdecc::aem::AemStreamInfoPayload;
namespace flag = atdecc::aem::stream_info_flags;

namespace {

constexpr ieee::Eui64 STREAM{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x01, 0x00, 0x02};
constexpr ieee::Eui48 DEST{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
constexpr ieee::Eui64 BRIDGE{0x80, 0x00, 0x00, 0x1C, 0xAB, 0x00, 0x00, 0x09};
constexpr uint32_t BOUND = flag::FAST_CONNECT | flag::SAVED_STATE | flag::CONNECTED;
constexpr uint32_t SETTLED = flag::STREAM_ID_VALID | flag::STREAM_DEST_MAC_VALID | flag::STREAM_VLAN_ID_VALID;

/// The SRP parameters a talker's PROBE_TX_RESPONSE gave.
constexpr atdecc::MilanSrpParameters PROBED{.stream_id = STREAM, .stream_dest_mac = DEST, .stream_vlan_id = 2};
/// A matching Talker Advertise, and a matching Talker Failed. The Advertise is given failure
/// fields it would never carry, to show that only a Talker Failed's are answered.
constexpr nanoavb::RegisteredTalker ADVERTISE{
    .dest_address = DEST,
    .vlan_id = 2,
    .failed = false,
    .accumulated_latency = 123'456,
    .failure_code = 7,
    .failure_bridge_id = BRIDGE};
constexpr nanoavb::RegisteredTalker FAILED{
    .dest_address = DEST,
    .vlan_id = 2,
    .failed = true,
    .accumulated_latency = 654'321,
    .failure_code = 1,
    .failure_bridge_id = BRIDGE};

/// The answer for @p sink, begun from a payload with every field set: a field Table 5.8 does
/// not mark valid has to come out zero.
auto answer(MilanSinkStreamInfo const& sink) -> AemStreamInfoPayload
{
    AemStreamInfoPayload out{};
    out.stream_id = BRIDGE;
    out.stream_dest_mac = ieee::Eui48{1, 2, 3, 4, 5, 6};
    out.stream_vlan_id = ieee::doublet_t{99};
    out.msrp_accumulated_latency = ieee::quadlet_t{99};
    out.msrp_failure_code = ieee::octet_t{99};
    out.msrp_failure_bridge_id = STREAM;
    out.flags = ieee::quadlet_t{fill_milan_sink_stream_info(sink, out)};
    return out;
}

/// The stream's id, address and VLAN of @p info are zero, and so are the MSRP fields.
auto nothing_valid(AemStreamInfoPayload const& info) -> bool
{
    return info.stream_id == ieee::Eui64{} && info.stream_dest_mac == ieee::Eui48{} && info.stream_vlan_id.get() == 0 &&
        info.msrp_accumulated_latency.get() == 0 && info.msrp_failure_code.get() == 0 &&
        info.msrp_failure_bridge_id == ieee::Eui64{};
}

}  // namespace

TEST(milan_sink_stream_info, an_input_that_is_not_bound_sets_no_flag_and_no_field)
{
    auto const info = answer(MilanSinkStreamInfo{});
    EXPECT_EQ(info.flags.get(), 0U);
    EXPECT_TRUE(nothing_valid(info));
    // STREAMING_WAIT is undefined for an input that is not bound: it is left clear.
    EXPECT_EQ(answer(MilanSinkStreamInfo{.stopped = true}).flags.get(), 0U);
}

TEST(milan_sink_stream_info, a_bound_input_that_is_not_settled_is_connected_and_registers_nothing)
{
    // FAST_CONNECT, SAVED_STATE and CONNECTED "if the Stream Input is bound"; the stream's
    // fields are valid "if, and only if, the Stream Input is settled".
    auto const info = answer(MilanSinkStreamInfo{.bound = true, .srp = PROBED, .talker = ADVERTISE});
    EXPECT_EQ(info.flags.get(), BOUND | flag::NOT_REGISTERING_SRP);
    EXPECT_TRUE(nothing_valid(info));

    auto const stopped = answer(MilanSinkStreamInfo{.bound = true, .stopped = true});
    EXPECT_EQ(stopped.flags.get(), BOUND | flag::NOT_REGISTERING_SRP | flag::STREAMING_WAIT);
}

TEST(milan_sink_stream_info, a_settled_input_gives_what_its_talker_answered_the_probe_with)
{
    auto const info = answer(MilanSinkStreamInfo{.bound = true, .settled = true, .srp = PROBED});
    EXPECT_EQ(info.flags.get(), BOUND | SETTLED | flag::NOT_REGISTERING_SRP);
    EXPECT_EQ(info.stream_id, STREAM);
    EXPECT_EQ(info.stream_dest_mac, DEST);
    EXPECT_EQ(info.stream_vlan_id.get(), 2);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), 0U);
    EXPECT_EQ(info.msrp_failure_code.get(), 0);

    // A talker that named no VLAN: the field is the 0 it gave, and still marked valid.
    auto no_vlan = PROBED;
    no_vlan.stream_vlan_id = 0;
    auto const zero = answer(MilanSinkStreamInfo{.bound = true, .settled = true, .srp = no_vlan});
    EXPECT_EQ(zero.flags.get(), BOUND | SETTLED | flag::NOT_REGISTERING_SRP);
    EXPECT_EQ(zero.stream_vlan_id.get(), 0);
}

TEST(milan_sink_stream_info, a_registered_talker_advertise_gives_the_latency_and_no_failure)
{
    // MSRP_ACC_LAT_VALID "has the opposite value of the NOT_REGISTERING_SRP bit".
    auto const info = answer(MilanSinkStreamInfo{.bound = true, .settled = true, .srp = PROBED, .talker = ADVERTISE});
    EXPECT_EQ(info.flags.get(), BOUND | SETTLED | flag::MSRP_ACC_LAT_VALID);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), 123'456U);
    EXPECT_EQ(info.msrp_failure_code.get(), 0);
    EXPECT_EQ(info.msrp_failure_bridge_id, ieee::Eui64{});

    auto const stopped =
        answer(MilanSinkStreamInfo{.bound = true, .settled = true, .stopped = true, .srp = PROBED, .talker = ADVERTISE});
    EXPECT_EQ(stopped.flags.get(), BOUND | SETTLED | flag::MSRP_ACC_LAT_VALID | flag::STREAMING_WAIT);
}

TEST(milan_sink_stream_info, a_registered_talker_failed_gives_the_latency_the_bridge_and_the_code)
{
    // MSRP_FAILURE_VALID "has the same value as the SRP_REGISTRATION_FAILED bit".
    auto const info = answer(MilanSinkStreamInfo{.bound = true, .settled = true, .srp = PROBED, .talker = FAILED});
    EXPECT_EQ(
        info.flags.get(), BOUND | SETTLED | flag::MSRP_ACC_LAT_VALID | flag::SRP_REGISTRATION_FAILED | flag::MSRP_FAILURE_VALID);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), 654'321U);
    EXPECT_EQ(info.msrp_failure_code.get(), 1);
    EXPECT_EQ(info.msrp_failure_bridge_id, BRIDGE);
    EXPECT_EQ(info.stream_id, STREAM);
}

//
// A stream output - Milan v1.3 Table 5.9
//

namespace {

using srp::msrp::ListenerDeclaration;

/// What the table marks valid for a stream output at any time.
constexpr uint32_t KNOWN =
    flag::STREAM_ID_VALID | flag::STREAM_DEST_MAC_VALID | flag::STREAM_VLAN_ID_VALID | flag::MSRP_ACC_LAT_VALID;

}  // namespace

TEST(milan_source_stream_info, an_output_that_declares_nothing_marks_only_what_it_always_knows)
{
    EXPECT_EQ(milan_source_stream_info_flags(MilanSourceStreamInfo{}), KNOWN);
    // A Listener attribute registered for a stream that is not declared makes no flag: each of
    // the three is of a stream output "declaring a Talker Advertise".
    EXPECT_EQ(milan_source_stream_info_flags(MilanSourceStreamInfo{.listener = ListenerDeclaration::Ready}), KNOWN);
    EXPECT_EQ(milan_source_stream_info_flags(MilanSourceStreamInfo{.listener = ListenerDeclaration::AskingFailed}), KNOWN);
}

TEST(milan_source_stream_info, a_declared_output_with_no_listener_attribute_is_not_registering)
{
    EXPECT_EQ(milan_source_stream_info_flags(MilanSourceStreamInfo{.declared = true}), KNOWN | flag::NOT_REGISTERING_SRP);
    // A registration that carries no declaration is no Listener attribute.
    EXPECT_EQ(
        milan_source_stream_info_flags(MilanSourceStreamInfo{.declared = true, .listener = ListenerDeclaration::Ignore}),
        KNOWN | flag::NOT_REGISTERING_SRP);
}

TEST(milan_source_stream_info, a_listener_ready_or_ready_failed_connects_a_declared_output)
{
    EXPECT_EQ(
        milan_source_stream_info_flags(MilanSourceStreamInfo{.declared = true, .listener = ListenerDeclaration::Ready}),
        KNOWN | flag::CONNECTED);
    EXPECT_EQ(
        milan_source_stream_info_flags(MilanSourceStreamInfo{.declared = true, .listener = ListenerDeclaration::ReadyFailed}),
        KNOWN | flag::CONNECTED);
}

TEST(milan_source_stream_info, a_listener_asking_failed_is_a_failed_registration)
{
    EXPECT_EQ(
        milan_source_stream_info_flags(MilanSourceStreamInfo{.declared = true, .listener = ListenerDeclaration::AskingFailed}),
        KNOWN | flag::SRP_REGISTRATION_FAILED);
}

TEST(milan_source_stream_info, the_three_flags_table_5_9_keeps_at_zero_are_never_set)
{
    for (auto const listener : {ListenerDeclaration::Ignore, ListenerDeclaration::AskingFailed, ListenerDeclaration::Ready}) {
        for (uint8_t const failure_code : {uint8_t{0}, uint8_t{7}}) {
            uint32_t const flags = milan_source_stream_info_flags(
                MilanSourceStreamInfo{.declared = true, .listener = listener, .failure_code = failure_code});
            EXPECT_EQ(flags & (flag::FAST_CONNECT | flag::SAVED_STATE | flag::STREAMING_WAIT), 0U);
        }
    }
}

// Table 5.9: the failure fields "shall contain valid information when the Stream Output is
// declaring a Talker Failed attribute", as an output whose latency grew does (IEEE 802.1Q
// 35.2.2.8.6, Failure Code 7). An output that declares a Talker Advertise, or nothing, has none.
TEST(milan_source_stream_info, an_output_that_declares_a_talker_failed_marks_its_failure_valid)
{
    MilanSourceStreamInfo const failed{.declared = true, .listener = ListenerDeclaration::Ready, .failure_code = 7};
    EXPECT_EQ(milan_source_stream_info_flags(failed), KNOWN | flag::CONNECTED | flag::MSRP_FAILURE_VALID);
    for (bool const declared : {false, true}) {
        EXPECT_EQ(milan_source_stream_info_flags(MilanSourceStreamInfo{.declared = declared}) & flag::MSRP_FAILURE_VALID, 0U);
    }
}

TEST(milan_sink_stream_info, the_flags_have_the_values_of_table_5_8)
{
    EXPECT_EQ(flag::FAST_CONNECT, 0x00000002U);
    EXPECT_EQ(flag::SAVED_STATE, 0x00000004U);
    EXPECT_EQ(flag::STREAMING_WAIT, 0x00000008U);
    EXPECT_EQ(flag::SRP_REGISTRATION_FAILED, 0x00000040U);
    EXPECT_EQ(flag::NOT_REGISTERING_SRP, 0x01000000U);
    EXPECT_EQ(flag::STREAM_VLAN_ID_VALID, 0x02000000U);
    EXPECT_EQ(flag::CONNECTED, 0x04000000U);
    EXPECT_EQ(flag::MSRP_FAILURE_VALID, 0x08000000U);
    EXPECT_EQ(flag::STREAM_DEST_MAC_VALID, 0x10000000U);
    EXPECT_EQ(flag::MSRP_ACC_LAT_VALID, 0x20000000U);
    EXPECT_EQ(flag::STREAM_ID_VALID, 0x40000000U);
    EXPECT_EQ(flag::STREAM_FORMAT_VALID, 0x80000000U);
}

// IEEE 1722.1-2021 7.4.16.2: for a STREAM_OUTPUT msrp_accumulated_latency "is the value that is being advertised by
// the Talker itself". The 48 octets of IEEE 1722.1-2013 carried the presentation time offset there. Which one a
// response carries goes by its length.
TEST(talker_stream_info, the_latency_field_goes_by_the_length_of_the_response)
{
    EXPECT_EQ(talker_latency_field(AemStreamInfoPayload::LENGTH, 145'960, 2'000'000), uint64_t{2'000'000});
    EXPECT_EQ(talker_latency_field(atdecc::aem::AEM_STREAM_INFO_2021_LENGTH, 145'960, 2'000'000), uint64_t{145'960});
}

// 7.4.16.2: stream_dest_mac is "zero (00-00-00-00-00-00) if there is no address", and "the STREAM_DEST_MAC_VALID flag
// is set only when this field contains a valid destination address."
TEST(talker_stream_info, a_talker_with_no_address_of_its_own_now_claims_none)
{
    AemStreamInfoPayload info{};
    info.stream_dest_mac = ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
    info.stream_vlan_id = ieee::doublet_t{2};
    info.flags = ieee::quadlet_t{SETTLED | flag::MSRP_ACC_LAT_VALID | flag::CONNECTED | flag::STREAM_FORMAT_VALID};
    withhold_talker_address(info);
    EXPECT_TRUE(info.stream_dest_mac == ieee::Eui48{});
    // Only that flag goes: the stream's id and VLAN are its own whatever MAAP is doing.
    EXPECT_EQ(
        info.flags.get(),
        flag::STREAM_ID_VALID | flag::STREAM_VLAN_ID_VALID | flag::MSRP_ACC_LAT_VALID | flag::CONNECTED |
            flag::STREAM_FORMAT_VALID);
    EXPECT_EQ(info.stream_vlan_id.get(), 2);
}

// Milan v1.3 Table 5.9: STREAM_DEST_MAC_VALID is required only while a Talker Advertise or Talker Failed is declared,
// and the field is undefined otherwise. A Milan output with no address of its own keeps the one it had.
TEST(talker_stream_info, a_milan_talker_with_no_address_of_its_own_marks_it_valid_only_while_declaring)
{
    AemStreamInfoPayload info{};
    info.stream_dest_mac = ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
    info.flags = ieee::quadlet_t{SETTLED | flag::MSRP_ACC_LAT_VALID | flag::STREAM_FORMAT_VALID};
    auto undeclared = info;
    withhold_talker_address(MilanSourceStreamInfo{}, undeclared);
    EXPECT_TRUE(undeclared.stream_dest_mac == info.stream_dest_mac);
    EXPECT_EQ(undeclared.flags.get(), info.flags.get() & ~flag::STREAM_DEST_MAC_VALID);
    auto declared = info;
    withhold_talker_address(MilanSourceStreamInfo{.declared = true}, declared);
    EXPECT_TRUE(declared == info);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_stream_info_test)
