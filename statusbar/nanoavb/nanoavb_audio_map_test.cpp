// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Dynamic audio mappings of STREAM_PORT_INPUTs and STREAM_PORT_OUTPUTs (IEEE 1722.1-2021 Clauses
// 7.4.44-7.4.46, Milan v1.3 Sections 5.4.2.26-5.4.2.28): partitions, the BAD_ARGUMENTS rules of
// each direction, atomicity, the lock and notifications.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::nanoavb;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;

namespace {

Eui64 const US{0xAA, 0, 0, 0, 0, 0, 0, 0x70};
Eui64 const CONTROLLER_A{0xC0, 0, 0, 0, 0, 0, 0, 0x0A};
Eui64 const CONTROLLER_B{0xC0, 0, 0, 0, 0, 0, 0, 0x0B};
Eui48 const MAC_A{0x02, 0, 0, 0, 0, 0x0A};
Eui48 const MAC_B{0x02, 0, 0, 0, 0, 0x0B};

/// A store with room for more than any port of the model below: a test of the store's own limit
/// fills it with mappings the model does not decide.
constexpr DynamicAudioMapRoom ROOMY{.total = 1024, .port = 1024};

constexpr uint64_t AAF_4CH_48K = 0x0205022001006000ULL;
constexpr uint64_t AAF_8CH_96K = 0x020702200200C000ULL;
constexpr uint64_t AAF_200CH_48K = 0x0205022032006000ULL;
constexpr uint64_t CRF_48K = 0x041060010000BB80ULL;

/// AUDIO_UNIT 0 at 48 kHz. STREAM_PORT_INPUT 0: four 1-channel clusters, 1: one 200-channel
/// cluster, 2: a static map; STREAM_INPUT 0: 4 ch 48 kHz, 1: 8 ch 96 kHz, 2: CRF.
/// STREAM_PORT_OUTPUT 0: two 1-channel clusters; STREAM_OUTPUT 0: 4 ch 48 kHz listing 8 ch 96 kHz
/// too, 1: 200 ch 48 kHz, 2: 8 ch 96 kHz.
class Model final : public AemEntityHandler
{
  public:
    auto on_get_entity(DescriptorId /*id*/, DescriptorEntity& desc) -> bool override
    {
        desc.configurations_count = uint16_t{2};  // the same ports in both
        return true;
    }
    auto on_get_audio_unit(DescriptorId id, DescriptorAudioUnit& desc) -> bool override
    {
        if (id.ref.descriptor_index != 0) {
            return false;
        }
        desc.number_of_stream_input_ports = uint16_t{3};
        desc.base_stream_input_port = uint16_t{0};
        desc.number_of_stream_output_ports = uint16_t{1};
        desc.current_sampling_rate = unit_rate;
        return true;
    }
    auto on_get_stream_port(DescriptorId id, DescriptorStreamPort& desc) -> bool override
    {
        if ((id.ref.descriptor_type == DESCRIPTOR_STREAM_PORT_OUTPUT) && (id.ref.descriptor_index == 0)) {
            desc.number_of_clusters = uint16_t{2};
            desc.base_cluster = uint16_t{6};
            desc.port_flags = output_flags;
            return true;
        }
        if ((id.ref.descriptor_type != DESCRIPTOR_STREAM_PORT_INPUT) || (id.ref.descriptor_index > 2)) {
            return false;
        }
        std::array<uint16_t, 3> const base{0, input_1_base_cluster, 5};
        std::array<uint16_t, 3> const clusters{4, input_1_clusters, 1};
        desc.number_of_clusters = clusters.at(id.ref.descriptor_index);
        desc.base_cluster = base.at(id.ref.descriptor_index);
        desc.port_flags = id.ref.descriptor_index == 0 ? port0_flags : uint16_t{0};
        desc.number_of_maps = static_cast<uint16_t>(id.ref.descriptor_index == 2 ? 1 : 0);
        return true;
    }
    auto on_get_audio_cluster(DescriptorId id, DescriptorAudioCluster& desc) -> bool override
    {
        if (id.ref.descriptor_index > 7) {
            return false;
        }
        bool const wide = id.ref.descriptor_index == 4;
        bool const second = (id.ref.configuration_index == 1) && (second_configuration_wide != 0);
        desc.channel_count = static_cast<uint16_t>(wide ? (second ? second_configuration_wide : 200) : 1);
        return true;
    }
    auto on_get_stream(DescriptorId id, DescriptorStream& desc) -> bool override
    {
        bool const output = id.ref.descriptor_type == DESCRIPTOR_STREAM_OUTPUT;
        auto const& formats = output ? output_formats : input_formats;
        if (((!output) && (id.ref.descriptor_type != DESCRIPTOR_STREAM_INPUT)) || (id.ref.descriptor_index >= formats.size())) {
            return false;
        }
        desc.current_format.from_uint64(formats.at(id.ref.descriptor_index));
        if ((!output) && input_peers && (id.ref.descriptor_index < 2)) {
            (void)desc.push_redundant_stream(static_cast<uint16_t>(1 - id.ref.descriptor_index));
        }
        if (output && (id.ref.descriptor_index == 0)) {
            (void)desc.push_stream_format(Eui64{}.from_uint64(AAF_4CH_48K));
            (void)desc.push_stream_format(Eui64{}.from_uint64(AAF_8CH_96K));
        }
        return true;
    }

    /// SET_STREAM_FORMAT and SET_SAMPLING_RATE change the model; any SET may make a local mapping
    /// change of its own.
    auto on_set_descriptor_value(uint16_t const command_type, DescriptorId id, std::span<uint8_t const> value) -> uint8_t override
    {
        if ((command_type == AEM_COMMAND_SET_STREAM_FORMAT) && (value.size() >= 8)) {
            ieee::octlet_t word{};
            span_load(word, value.first(8));
            auto& formats = id.ref.descriptor_type == DESCRIPTOR_STREAM_OUTPUT ? output_formats : input_formats;
            formats.at(id.ref.descriptor_index) = word.get();
        }
        if ((command_type == AEM_COMMAND_SET_SAMPLING_RATE) && (value.size() >= 4)) {
            ieee::quadlet_t rate{};
            span_load(rate, value.first(4));
            unit_rate = rate.get();
        }
        if ((aem != nullptr) && (!added_on_set.empty())) {
            (void)aem->apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 0, added_on_set, {});
        }
        return AEM_STATUS_SUCCESS;
    }

    AemCommandHandler* aem{nullptr};
    std::vector<DynamicAudioMapping> added_on_set;
    uint32_t unit_rate{48000};
    uint16_t port0_flags{0};
    /// STREAM_PORT_INPUT 1's cluster range.
    uint16_t input_1_base_cluster{4};
    uint16_t input_1_clusters{1};
    uint16_t output_flags{0};
    /// STREAM_INPUT 0 and 1 name each other as redundant peers.
    bool input_peers{false};
    /// Not 0: configuration 1's wide cluster has this many channels (configuration 0's has 200).
    uint16_t second_configuration_wide{0};
    std::array<uint64_t, 3> input_formats{AAF_4CH_48K, AAF_8CH_96K, CRF_48K};
    std::array<uint64_t, 3> output_formats{AAF_4CH_48K, AAF_200CH_48K, AAF_8CH_96K};
};

struct Sent
{
    Eui48 dest{};
    AemDu header{};
    std::vector<uint8_t> body;
};

struct Bench
{
    Model model;
    AemCommandHandler aem{model};
    std::unique_ptr<DynamicAudioMaps> maps{std::make_unique<DynamicAudioMaps>(ROOMY)};
    std::vector<Sent> sent;
    /// What the data plane was handed, the port it was for, and what it answers.
    std::vector<std::vector<DynamicAudioMapping>> applied;
    std::vector<std::pair<uint16_t, uint16_t>> applied_to;
    uint8_t verdict{AEM_STATUS_SUCCESS};

    Bench()
    {
        aem.set_profile(AemCommandHandler::Profile::milan13);  // the requester left out of the fan-out
        aem.set_entity_id(US);
        aem.set_dynamic_audio_maps(maps.get());
        aem.set_send_response([this](Eui48 const& dest, std::span<uint8_t const> bytes) {
            Sent s{.dest = dest};
            span_load(s.header, bytes.first(AemDu::LENGTH));
            s.body.assign(bytes.begin() + AemDu::LENGTH, bytes.end());
            sent.push_back(std::move(s));
            return true;
        });
        aem.set_on_audio_mappings_changed([this](uint16_t const type, uint16_t const port, std::span<DynamicAudioMapping const> m) {
            applied.emplace_back(m.begin(), m.end());
            applied_to.emplace_back(type, port);
            return verdict;
        });
        command(CONTROLLER_A, MAC_A, AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, {});
        command(CONTROLLER_B, MAC_B, AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, {});
        sent.clear();
    }

    /// Send a command; the solicited response's status and body.
    auto command(Eui64 const& controller, Eui48 const& mac, uint16_t const type, std::span<uint8_t const> body) -> Sent
    {
        AemDu cmd{};
        cmd.init_command(type, static_cast<uint16_t>(AemDu::AEM_DATA_LENGTH + body.size()));
        cmd.target_entity_id = US;
        cmd.controller_entity_id = controller;
        std::vector<uint8_t> packet(AemDu::LENGTH + body.size());
        span_store(std::span<uint8_t>{packet}.first(AemDu::LENGTH), cmd);
        std::ranges::copy(body, packet.begin() + AemDu::LENGTH);
        size_t const before = sent.size();
        (void)aem.process_packet(mac, packet, US);
        for (size_t i = before; i < sent.size(); ++i) {
            if (!sent[i].header.is_unsolicited()) {
                return sent[i];
            }
        }
        return {};
    }

    auto mappings(
        bool const add,
        uint16_t const port,
        std::vector<DynamicAudioMapping> const& list,
        Eui64 const& from = CONTROLLER_A,
        uint16_t const type = DESCRIPTOR_STREAM_PORT_INPUT) -> uint8_t
    {
        std::vector<uint8_t> body(8 + (list.size() * 8));
        AemAudioMappingsCommandHeader header{};
        header.descriptor_type = type;
        header.descriptor_index = port;
        header.number_of_mappings = static_cast<uint16_t>(list.size());
        span_store(std::span{body}.first(8), header);
        for (size_t i = 0; i < list.size(); ++i) {
            AemAudioMapping wire{};
            wire.stream_index = list[i].stream_index;
            wire.stream_channel = list[i].stream_channel;
            wire.cluster_offset = list[i].cluster_offset;
            wire.cluster_channel = list[i].cluster_channel;
            span_store(std::span{body}.subspan(8 + (i * 8), 8), wire);
        }
        auto const r = command(
            from,
            from == CONTROLLER_A ? MAC_A : MAC_B,
            add ? AEM_COMMAND_ADD_AUDIO_MAPPINGS : AEM_COMMAND_REMOVE_AUDIO_MAPPINGS,
            body);
        // Every response echoes the command.
        EXPECT_TRUE(r.body == body);
        return r.header.status();
    }

    struct Map
    {
        uint8_t status{0};
        uint16_t number_of_maps{0};
        std::vector<DynamicAudioMapping> mappings;
    };
    auto get_map(uint16_t const port, uint16_t const map_index, uint16_t const type = DESCRIPTOR_STREAM_PORT_INPUT) -> Map
    {
        AemGetAudioMapCommandPayload cmd{};
        cmd.descriptor_type = type;
        cmd.descriptor_index = port;
        cmd.map_index = map_index;
        std::array<uint8_t, AemGetAudioMapCommandPayload::LENGTH> body{};
        span_store(body, cmd);
        auto const r = command(CONTROLLER_A, MAC_A, AEM_COMMAND_GET_AUDIO_MAP, body);
        Map out{.status = r.header.status()};
        if (r.body.size() >= AemAudioMapResponseHeader::LENGTH) {
            AemAudioMapResponseHeader resp{};
            span_load(resp, std::span<uint8_t const>{r.body}.first(AemAudioMapResponseHeader::LENGTH));
            out.number_of_maps = resp.number_of_maps.get();
            EXPECT_EQ(r.body.size(), AemAudioMapResponseHeader::LENGTH + (size_t{resp.number_of_mappings.get()} * 8));
            for (size_t i = 0; i < resp.number_of_mappings.get(); ++i) {
                AemAudioMapping wire{};
                span_load(wire, std::span<uint8_t const>{r.body}.subspan(AemAudioMapResponseHeader::LENGTH + (i * 8), 8));
                out.mappings.push_back(
                    {.stream_index = wire.stream_index.get(),
                     .stream_channel = wire.stream_channel.get(),
                     .cluster_offset = wire.cluster_offset.get(),
                     .cluster_channel = wire.cluster_channel.get()});
            }
        }
        return out;
    }

    auto notified(uint16_t const type, Eui48 const& dest) const -> int
    {
        int n = 0;
        for (auto const& s : sent) {
            n += (s.header.is_unsolicited() && (s.header.command_code() == type) && (s.dest == dest)) ? 1 : 0;
        }
        return n;
    }

    /// SET_STREAM_FORMAT of STREAM_INPUT @p index to @p format: its status.
    auto set_input_format(uint16_t const index, uint64_t const format) -> uint8_t
    {
        std::array<uint8_t, AemStreamFormatPayload::LENGTH> body{};
        span_store(body, AemStreamFormatPayload{.descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = index});
        span_store(std::span{body}.subspan(4), ieee::octlet_t{format});
        return command(CONTROLLER_A, MAC_A, AEM_COMMAND_SET_STREAM_FORMAT, body).header.status();
    }

    /// SET_SAMPLING_RATE of AUDIO_UNIT 0 to @p rate: its status.
    auto set_unit_rate(uint32_t const rate) -> uint8_t
    {
        std::array<uint8_t, AemSamplingRatePayload::LENGTH> body{};
        span_store(
            body, AemSamplingRatePayload{.descriptor_type = DESCRIPTOR_AUDIO_UNIT, .descriptor_index = 0, .sampling_rate = rate});
        return command(CONTROLLER_A, MAC_A, AEM_COMMAND_SET_SAMPLING_RATE, body).header.status();
    }

    /// Lock the entity for controller B.
    void lock_for_b()
    {
        std::array<uint8_t, AemLockEntityPayload::LENGTH> lock_body{};
        span_store(lock_body, AemLockEntityPayload{});
        EXPECT_EQ(command(CONTROLLER_B, MAC_B, AEM_COMMAND_LOCK_ENTITY, lock_body).header.status(), AEM_STATUS_SUCCESS);
    }
};

auto m(uint16_t const stream, uint16_t const stream_ch, uint16_t const cluster, uint16_t const cluster_ch = 0)
    -> DynamicAudioMapping
{
    return {.stream_index = stream, .stream_channel = stream_ch, .cluster_offset = cluster, .cluster_channel = cluster_ch};
}

/// Every cluster channel of input port 1, fed from stream 0's four channels in turn.
auto all_of_port_1() -> std::vector<DynamicAudioMapping>
{
    std::vector<DynamicAudioMapping> all;
    all.reserve(200);
    for (uint16_t ch = 0; ch < 200; ++ch) {
        all.push_back(m(0, static_cast<uint16_t>(ch % 4), 0, ch));
    }
    return all;
}

}  // namespace

// The commands answered NOT_IMPLEMENTED before the entity has dynamic ports to keep; so they still
// are for an entity that gives the handler no store.
TEST(nanoavb_audio_map, without_a_store_get_audio_map_is_not_implemented)
{
    Bench b;
    b.aem.set_dynamic_audio_maps(nullptr);
    EXPECT_EQ(b.get_map(0, 0).status, AEM_STATUS_NOT_IMPLEMENTED);
    EXPECT_TRUE(b.aem.dynamic_audio_maps() == nullptr);
}

// IEEE 1722.1-2021 Clause 7.4.44, Milan v1.3 Section 5.4.2.26: a dynamic port answers its maps;
// a static one is NOT_SUPPORTED, a port the model lacks NO_SUCH_DESCRIPTOR.
TEST(nanoavb_audio_map, a_dynamic_port_answers_its_maps)
{
    Bench b;
    auto const empty = b.get_map(0, 0);
    EXPECT_EQ(empty.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(empty.number_of_maps, uint16_t{1});
    EXPECT_TRUE(empty.mappings.empty());
    std::vector<DynamicAudioMapping> const held{m(0, 3, 0), m(0, 1, 1), m(0, 1, 2)};
    EXPECT_TRUE(b.maps->replace(DESCRIPTOR_STREAM_PORT_INPUT, 0, held));
    EXPECT_TRUE(b.get_map(0, 0).mappings == held);
    EXPECT_EQ(b.get_map(0, 1).status, AEM_STATUS_BAD_ARGUMENTS);  // one partition only
    EXPECT_EQ(b.get_map(2, 0).status, AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(b.get_map(3, 0).status, AEM_STATUS_NO_SUCH_DESCRIPTOR);
    EXPECT_TRUE(b.aem.has_dynamic_map(DESCRIPTOR_STREAM_PORT_INPUT, 0));
    EXPECT_FALSE(b.aem.has_dynamic_map(DESCRIPTOR_STREAM_PORT_INPUT, 2));
    EXPECT_TRUE(b.aem.has_dynamic_map(DESCRIPTOR_STREAM_PORT_OUTPUT, 0));
    EXPECT_FALSE(b.aem.has_dynamic_map(DESCRIPTOR_STREAM_PORT_OUTPUT, 1));
    EXPECT_TRUE(std::ranges::none_of(b.sent, [](Sent const& s) { return s.header.is_unsolicited(); }));
}

// Milan v1.3 Sections 5.4.1 and 5.4.2.26: under milan13, 200 cluster channels make two fixed
// partitions (176 + 24); number_of_maps is 2 whatever is mapped; map_index P answers the
// mappings of partition P only.
TEST(nanoavb_audio_map, partitions_of_176_cluster_channels)
{
    Bench b;
    auto empty = b.get_map(1, 1);
    EXPECT_EQ(empty.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(empty.number_of_maps, uint16_t{2});
    EXPECT_TRUE(empty.mappings.empty());
    EXPECT_EQ(b.get_map(1, 2).status, AEM_STATUS_BAD_ARGUMENTS);

    EXPECT_TRUE(b.maps->replace(DESCRIPTOR_STREAM_PORT_INPUT, 1, all_of_port_1()));
    auto const p0 = b.get_map(1, 0);
    auto const p1 = b.get_map(1, 1);
    EXPECT_EQ(p0.number_of_maps, uint16_t{2});
    EXPECT_EQ(p0.mappings.size(), size_t{176});
    EXPECT_EQ(p1.mappings.size(), size_t{24});
    EXPECT_TRUE((p0.mappings.front() == m(0, 0, 0, 0)) && (p0.mappings.back() == m(0, 175 % 4, 0, 175)));
    EXPECT_TRUE((p1.mappings.front() == m(0, 176 % 4, 0, 176)) && (p1.mappings.back() == m(0, 199 % 4, 0, 199)));
    EXPECT_TRUE(b.get_map(0, 0).mappings.empty());  // port 0 is a port of its own
}

// IEEE 1722.1-2021 Clause 9.2.1.1.7: under classic a partition stays within 524 octets of control
// data, so 200 cluster channels make four (62 + 62 + 62 + 14).
TEST(nanoavb_audio_map, a_classic_partition_fits_an_aecpdu)
{
    Bench b;
    b.aem.set_profile(AemCommandHandler::Profile::classic);
    EXPECT_TRUE(b.maps->replace(DESCRIPTOR_STREAM_PORT_INPUT, 1, all_of_port_1()));
    auto const p0 = b.get_map(1, 0);
    EXPECT_EQ(p0.number_of_maps, uint16_t{4});
    EXPECT_EQ(p0.mappings.size(), AemCommandHandler::AUDIO_MAP_MAPPINGS);
    EXPECT_EQ((AemAudioMapResponseHeader::LENGTH + (p0.mappings.size() * AemAudioMapping::LENGTH)) <= MAX_AEM_BODY, true);
    auto const p3 = b.get_map(1, 3);
    EXPECT_EQ(p3.mappings.size(), size_t{14});
    EXPECT_TRUE(p3.mappings.back() == m(0, 199 % 4, 0, 199));
    EXPECT_EQ(b.get_map(1, 4).status, AEM_STATUS_BAD_ARGUMENTS);
}

// Milan v1.3 Section 5.4.2.26: an output port partitions the Stream Outputs' channels, each stream
// counted at the most channels any format it lists has (8 + 200 + 8 here), so a format change
// moves no partition: 176 + 40 under milan13.
TEST(nanoavb_audio_map, an_output_port_is_partitioned_by_stream_channel)
{
    Bench b;
    std::vector<DynamicAudioMapping> const held{m(0, 3, 0), m(1, 167, 1), m(1, 168, 0), m(2, 0, 1)};
    EXPECT_TRUE(b.maps->replace(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, held));
    auto const p0 = b.get_map(0, 0, DESCRIPTOR_STREAM_PORT_OUTPUT);
    auto const p1 = b.get_map(0, 1, DESCRIPTOR_STREAM_PORT_OUTPUT);
    EXPECT_EQ(p0.status, AEM_STATUS_SUCCESS);
    EXPECT_EQ(p0.number_of_maps, uint16_t{2});
    EXPECT_TRUE(p0.mappings == (std::vector<DynamicAudioMapping>{m(0, 3, 0), m(1, 167, 1)}));
    EXPECT_TRUE(p1.mappings == (std::vector<DynamicAudioMapping>{m(1, 168, 0), m(2, 0, 1)}));
    EXPECT_EQ(b.get_map(0, 2, DESCRIPTOR_STREAM_PORT_OUTPUT).status, AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.get_map(0, 0).mappings.empty());  // the input ports' are apart
}

// Milan v1.3 5.4.5.3 and Table 5.20, LOCK_ENTITY: the other controller is told when the lock is taken and
// when it is let go, and of nothing else: the holder keeping its lock alive and an unlock of an entity
// nobody holds succeed without a notification.
TEST(nanoavb_lock_notification, only_a_lock_taken_or_let_go_is_notified)
{
    Bench b;
    std::array<uint8_t, AemLockEntityPayload::LENGTH> lock_body{};
    span_store(lock_body, AemLockEntityPayload{});
    AemLockEntityPayload unlock{};
    unlock.set_unlock(true);
    std::array<uint8_t, AemLockEntityPayload::LENGTH> unlock_body{};
    span_store(unlock_body, unlock);
    auto const from_b = [&b](std::span<uint8_t const> const body) {
        return b.command(CONTROLLER_B, MAC_B, AEM_COMMAND_LOCK_ENTITY, body).header.status();
    };

    // Nobody holds it: an unlock (the query of 5.4.2.2) succeeds and tells no one.
    EXPECT_EQ(from_b(unlock_body), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.notified(AEM_COMMAND_LOCK_ENTITY, MAC_A), 0);

    EXPECT_EQ(from_b(lock_body), AEM_STATUS_SUCCESS);  // taken
    EXPECT_EQ(b.notified(AEM_COMMAND_LOCK_ENTITY, MAC_A), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_LOCK_ENTITY, MAC_B), 0);  // the requester has the response

    EXPECT_EQ(from_b(lock_body), AEM_STATUS_SUCCESS);  // kept alive
    EXPECT_EQ(b.notified(AEM_COMMAND_LOCK_ENTITY, MAC_A), 1);

    EXPECT_EQ(from_b(unlock_body), AEM_STATUS_SUCCESS);  // let go
    EXPECT_EQ(b.notified(AEM_COMMAND_LOCK_ENTITY, MAC_A), 2);

    EXPECT_EQ(from_b(unlock_body), AEM_STATUS_SUCCESS);  // nothing to let go of
    EXPECT_EQ(b.notified(AEM_COMMAND_LOCK_ENTITY, MAC_A), 2);
}

// IEEE 1722.1-2021 Clauses 7.4.45, 7.4.46: an ADD and a REMOVE on a dynamic input port, each put in
// force through the data plane, answered first and notified to the other controller only.
TEST(nanoavb_audio_map, add_get_remove_and_notify)
{
    Bench b;
    // Channel 3 to cluster 0, channel 1 fanned out to clusters 1 and 2.
    EXPECT_EQ(b.mappings(true, 0, {m(0, 3, 0), m(0, 1, 2), m(0, 1, 1)}), AEM_STATUS_SUCCESS);
    std::vector<DynamicAudioMapping> const in_order{m(0, 3, 0), m(0, 1, 1), m(0, 1, 2)};
    EXPECT_TRUE(b.applied == std::vector<std::vector<DynamicAudioMapping>>{in_order});
    EXPECT_TRUE((b.applied_to.front() == std::pair<uint16_t, uint16_t>{DESCRIPTOR_STREAM_PORT_INPUT, 0}));
    EXPECT_TRUE(b.get_map(0, 0).mappings == in_order);
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_B), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_A), 0);  // the requester has the response

    // The same mapping again changes nothing: no data plane call, no
    // notification; nor does a refused REMOVE of what is not there.
    EXPECT_EQ(b.mappings(true, 0, {m(0, 3, 0)}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.mappings(false, 0, {m(0, 2, 3)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(b.applied.size(), size_t{1});
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_B), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_B), 0);

    // REMOVE: duplicates ignored.
    EXPECT_EQ(b.mappings(false, 0, {m(0, 1, 1), m(0, 1, 1)}), AEM_STATUS_SUCCESS);
    std::vector<DynamicAudioMapping> const left{m(0, 3, 0), m(0, 1, 2)};
    EXPECT_TRUE(b.get_map(0, 0).mappings == left);
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_B), 1);
    EXPECT_EQ(b.applied.size(), size_t{2});

    // A static map, and no such port.
    EXPECT_EQ(b.mappings(true, 2, {m(0, 0, 0)}), AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(b.mappings(true, 3, {m(0, 0, 0)}), AEM_STATUS_NO_SUCH_DESCRIPTOR);
}

// IEEE 1722.1-2021 Clause 7.4.46.1: a REMOVE listing one mapping the port does not hold removes none.
TEST(nanoavb_audio_map, a_remove_listing_a_mapping_not_held_removes_nothing)
{
    Bench b;
    std::vector<DynamicAudioMapping> const held{m(0, 0, 0), m(0, 1, 1)};
    EXPECT_EQ(b.mappings(true, 0, held), AEM_STATUS_SUCCESS);
    b.sent.clear();
    EXPECT_EQ(b.mappings(false, 0, {m(0, 0, 0), m(0, 1, 1), m(0, 2, 2)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.get_map(0, 0).mappings == held);
    EXPECT_EQ(b.applied.size(), size_t{1});
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_B), 0);
}

// IEEE 1722.1-2021 Clause 7.4.46.1: a REMOVE on a port holding none of the listed mappings is refused.
TEST(nanoavb_audio_map, a_remove_on_an_empty_port_is_refused)
{
    Bench b;
    EXPECT_EQ(b.mappings(false, 0, {m(0, 0, 0)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.applied.empty());
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_B), 0);
}

// Milan v1.3 Sections 5.4.2.28 and 5.4.5.3: a REMOVE listing each held mapping twice removes them
// and is notified to the other registered controllers.
TEST(nanoavb_audio_map, a_remove_listing_mappings_twice_removes_them_and_is_notified)
{
    Bench b;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0), m(0, 1, 1)}), AEM_STATUS_SUCCESS);
    b.sent.clear();
    EXPECT_EQ(b.mappings(false, 0, {m(0, 0, 0), m(0, 0, 0), m(0, 1, 1), m(0, 1, 1)}), AEM_STATUS_SUCCESS);
    EXPECT_TRUE(b.get_map(0, 0).mappings.empty());
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_B), 1);
}

// Milan v1.3 Section 5.4.2.27: each rule refuses BAD_ARGUMENTS and adds nothing.
TEST(nanoavb_audio_map, every_bad_arguments_rule_adds_nothing)
{
    Bench b;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0)}), AEM_STATUS_SUCCESS);
    b.applied.clear();
    std::vector<DynamicAudioMapping> const before{m(0, 0, 0)};
    auto const refused = [&b, &before](std::vector<DynamicAudioMapping> const& list) {
        // A valid mapping first: the whole command is refused, not just the bad one.
        auto with_good = list;
        with_good.insert(with_good.begin(), m(0, 2, 3));
        EXPECT_EQ(b.mappings(true, 0, with_good), AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_TRUE(b.get_map(0, 0).mappings == before);
    };
    refused({m(0, 4, 1)});     // a stream channel past the current format's 4
    refused({m(3, 0, 1)});     // no such stream input
    refused({m(2, 0, 1)});     // a CRF stream: no channels
    refused({m(0, 0, 4)});     // no cluster at offset 4 of port 0
    refused({m(0, 0, 1, 1)});  // cluster 1 has one channel
    refused({m(1, 0, 1)});     // stream 1 runs at 96 kHz, the unit at 48 kHz
    // Two in one command naming one cluster channel from different stream channels.
    refused({m(0, 1, 2), m(0, 2, 2)});
    // A cluster channel already mapped, from another stream channel.
    refused({m(0, 1, 0)});
    EXPECT_TRUE(b.applied.empty());
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_B), 1);  // only the first ADD
    // A count past the command's data.
    std::array<uint8_t, 16> short_body{0x00, 0x0E, 0x00, 0x00, 0x00, 0x05};
    EXPECT_EQ(b.command(CONTROLLER_A, MAC_A, AEM_COMMAND_ADD_AUDIO_MAPPINGS, short_body).header.status(), AEM_STATUS_BAD_ARGUMENTS);
    // REMOVE of a mapping naming nothing in the model.
    EXPECT_EQ(b.mappings(false, 0, {m(0, 0, 0), m(0, 0, 9)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.get_map(0, 0).mappings == before);

    // A port that converts rates accepts the 96 kHz stream (Section 5.4.2.27's
    // "if none of the SSRC and ASRC bits are set").
    b.model.port0_flags = PORT_FLAG_ASYNC_SAMPLE_RATE_CONV;
    EXPECT_EQ(b.mappings(true, 0, {m(1, 7, 1)}), AEM_STATUS_SUCCESS);
}

// Atomic: the data plane refusing leaves the mappings as they were; the lock
// keeps every other controller out.
TEST(nanoavb_audio_map, refused_by_the_data_plane_or_the_lock_changes_nothing)
{
    Bench b;
    b.verdict = AEM_STATUS_BAD_ARGUMENTS;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0), m(0, 1, 1)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.get_map(0, 0).mappings.empty());
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_B), 0);
    b.verdict = AEM_STATUS_SUCCESS;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0)}), AEM_STATUS_SUCCESS);

    b.lock_for_b();
    EXPECT_EQ(b.mappings(true, 0, {m(0, 1, 1)}), AEM_STATUS_ENTITY_LOCKED);
    EXPECT_EQ(b.mappings(false, 0, {m(0, 0, 0)}), AEM_STATUS_ENTITY_LOCKED);
    EXPECT_EQ(b.get_map(0, 0).mappings.size(), size_t{1});
    EXPECT_EQ(b.mappings(true, 0, {m(0, 1, 1)}, CONTROLLER_B), AEM_STATUS_SUCCESS);  // the holder may

    // Without a data plane hook, or a store, the commands are not implemented.
    b.aem.set_on_audio_mappings_changed({});
    EXPECT_EQ(b.mappings(true, 0, {m(0, 2, 2)}, CONTROLLER_B), AEM_STATUS_NOT_IMPLEMENTED);
    b.aem.set_dynamic_audio_maps(nullptr);
    EXPECT_EQ(b.mappings(false, 2, {m(0, 0, 0)}, CONTROLLER_B), AEM_STATUS_NOT_IMPLEMENTED);
}

// Every port's mappings share the store: an ADD that does not fit beside the other ports' is
// NO_RESOURCES, the port and the data plane left as they were.
TEST(nanoavb_audio_map, an_add_past_the_stores_capacity_is_refused)
{
    Bench b;
    std::vector<DynamicAudioMapping> others;
    others.reserve(ROOMY.total - 1);
    for (uint16_t i = 0; i < (ROOMY.total - 1); ++i) {
        others.push_back(m(0, 0, 0, i));
    }
    EXPECT_TRUE(b.maps->replace(DESCRIPTOR_STREAM_PORT_INPUT, 9, others));  // a port the entity seeded
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0)}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.mappings(true, 0, {m(0, 1, 1)}), AEM_STATUS_NO_RESOURCES);
    EXPECT_EQ(b.applied.size(), size_t{1});
    EXPECT_TRUE(b.get_map(0, 0).mappings == (std::vector<DynamicAudioMapping>{m(0, 0, 0)}));
    EXPECT_EQ(b.maps->size(), ROOMY.total);
}

// Milan v1.3 Section 5.4.5.3: the largest ADD an AECPDU carries (63 mappings, 512 octets) is
// answered first, then notified to the other controller as the command it was.
TEST(nanoavb_audio_map, a_full_add_is_answered_before_it_is_notified)
{
    Bench b;
    std::vector<DynamicAudioMapping> full;
    full.reserve(63);
    for (uint16_t ch = 0; ch < 63; ++ch) {
        full.push_back(m(0, static_cast<uint16_t>(ch % 4), 0, ch));
    }
    EXPECT_EQ(b.mappings(true, 1, full), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.sent.size(), size_t{2});
    if (b.sent.size() != 2) {
        return;
    }
    EXPECT_FALSE(b.sent[0].header.is_unsolicited());
    EXPECT_TRUE(b.sent[0].dest == MAC_A);
    EXPECT_TRUE(b.sent[1].header.is_unsolicited());
    EXPECT_TRUE(b.sent[1].dest == MAC_B);
    EXPECT_EQ(b.sent[1].body.size(), MAX_AEM_BODY);
    EXPECT_TRUE(b.sent[1].body == b.sent[0].body);
}

// Milan v1.3 Sections 5.4.2.27 and 5.4.2.28: a controller changes a dynamic STREAM_PORT_OUTPUT's
// mappings too. The rule runs the other way from an input's: a stream channel is fed from one
// cluster channel, and a cluster channel may feed several stream channels.
TEST(nanoavb_audio_map, a_controller_maps_an_output_port_by_the_output_rule)
{
    Bench b;
    auto const add_out = [&b](std::vector<DynamicAudioMapping> const& list) {
        return b.mappings(true, 0, list, CONTROLLER_A, DESCRIPTOR_STREAM_PORT_OUTPUT);
    };
    EXPECT_EQ(add_out({m(0, 0, 0)}), AEM_STATUS_SUCCESS);
    EXPECT_TRUE((b.applied_to.back() == std::pair<uint16_t, uint16_t>{DESCRIPTOR_STREAM_PORT_OUTPUT, 0}));
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_B), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_A), 0);
    // One cluster channel fanned out to a second stream channel.
    EXPECT_EQ(add_out({m(0, 1, 0)}), AEM_STATUS_SUCCESS);
    std::vector<DynamicAudioMapping> const fanned{m(0, 0, 0), m(0, 1, 0)};
    EXPECT_TRUE(b.get_map(0, 0, DESCRIPTOR_STREAM_PORT_OUTPUT).mappings == fanned);

    // Two cluster channels into one stream channel, in one command or beside one held.
    EXPECT_EQ(add_out({m(0, 2, 0), m(0, 2, 1)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(add_out({m(0, 0, 1)}), AEM_STATUS_BAD_ARGUMENTS);
    // A channel past the current format (the listed 8-channel one is not in force), a stream at
    // 96 kHz under a 48 kHz unit, a cluster the port lacks.
    EXPECT_EQ(add_out({m(0, 4, 1)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(add_out({m(2, 0, 1)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(add_out({m(0, 2, 2)}), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.get_map(0, 0, DESCRIPTOR_STREAM_PORT_OUTPUT).mappings == fanned);
    EXPECT_EQ(b.applied.size(), size_t{2});
    // A port that converts rates accepts the 96 kHz stream.
    b.model.output_flags = PORT_FLAG_SYNC_SAMPLE_RATE_CONV;
    EXPECT_EQ(add_out({m(2, 0, 1)}), AEM_STATUS_SUCCESS);

    EXPECT_EQ(b.mappings(false, 0, {m(0, 1, 0)}, CONTROLLER_A, DESCRIPTOR_STREAM_PORT_OUTPUT), AEM_STATUS_SUCCESS);
    EXPECT_TRUE(b.get_map(0, 0, DESCRIPTOR_STREAM_PORT_OUTPUT).mappings == (std::vector<DynamicAudioMapping>{m(0, 0, 0)}));
    EXPECT_TRUE(b.get_map(0, 1, DESCRIPTOR_STREAM_PORT_OUTPUT).mappings == (std::vector<DynamicAudioMapping>{m(2, 0, 1)}));
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_B), 1);
    EXPECT_TRUE(b.get_map(0, 0).mappings.empty());  // the input ports' are apart
}

// seed_audio_mappings (an entity's default, a restore): validated as an ADD onto an empty port,
// kept without the data plane hook, notified to nobody; for either direction.
TEST(nanoavb_audio_map, seeded_mappings_are_kept_untold)
{
    Bench b;
    std::vector<DynamicAudioMapping> const identity{m(0, 0, 0), m(0, 1, 1), m(0, 2, 2), m(0, 3, 3)};
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 0, identity), AEM_STATUS_SUCCESS);
    EXPECT_TRUE(b.get_map(0, 0).mappings == identity);
    std::vector<DynamicAudioMapping> const swapped{m(0, 1, 0), m(0, 0, 1)};
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 0, swapped), AEM_STATUS_SUCCESS);
    EXPECT_TRUE(b.get_map(0, 0).mappings == swapped);
    std::vector<DynamicAudioMapping> const bad{m(0, 0, 0), m(0, 9, 1)};
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 0, bad), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.get_map(0, 0).mappings == swapped);
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 2, identity), AEM_STATUS_NOT_SUPPORTED);
    // An output port, by its rule: two cluster channels into one stream channel is refused.
    std::vector<DynamicAudioMapping> const out{m(0, 0, 0), m(0, 1, 0)};
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, out), AEM_STATUS_SUCCESS);
    std::vector<DynamicAudioMapping> const merged{m(0, 0, 0), m(0, 0, 1)};
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, merged), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(b.get_map(0, 0, DESCRIPTOR_STREAM_PORT_OUTPUT).mappings == out);
    EXPECT_TRUE(b.applied.empty());
    EXPECT_TRUE((b.sent.size() == 4) && std::ranges::none_of(b.sent, [](Sent const& s) { return s.header.is_unsolicited(); }));
}

// apply_local_audio_mappings: a REMOVE then an ADD by the entity, one data plane call,
// every controller told what changed (63 mappings an AECPDU); locked out.
TEST(nanoavb_audio_map, a_local_change_is_routed_once_and_told_in_pdus)
{
    Bench b;
    std::vector<DynamicAudioMapping> hundred;
    hundred.reserve(100);
    for (uint16_t ch = 0; ch < 100; ++ch) {
        hundred.push_back(m(0, static_cast<uint16_t>(ch % 4), 0, ch));
    }
    EXPECT_EQ(b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 1, hundred, {}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.applied.size(), size_t{1});
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_A), 2);  // 63 + 37
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_B), 2);
    size_t told = 0;
    for (auto const& s : b.sent) {
        AemAudioMappingsCommandHeader header{};
        span_load(header, std::span<uint8_t const>{s.body}.first(AemAudioMappingsCommandHeader::LENGTH));
        EXPECT_EQ(s.body.size(), AemAudioMappingsCommandHeader::LENGTH + (size_t{header.number_of_mappings.get()} * 8));
        told += s.dest == MAC_A ? header.number_of_mappings.get() : 0U;
    }
    EXPECT_EQ(told, size_t{100});

    // Remap cluster channel 0 from stream channel 1: a REMOVE and an ADD of one each.
    b.sent.clear();
    std::vector<DynamicAudioMapping> const old_one{m(0, 0, 0, 0)};
    std::vector<DynamicAudioMapping> const new_one{m(0, 1, 0, 0)};
    EXPECT_EQ(b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 1, new_one, old_one), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.applied.size(), size_t{2});
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_A), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_A), 1);
    EXPECT_TRUE(b.get_map(1, 0).mappings.front() == new_one.front());

    // The same again changes nothing; a bad ADD refuses the REMOVE with it.
    b.sent.clear();
    EXPECT_EQ(b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 1, new_one, {}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(
        b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 1, std::vector{m(0, 9, 0, 1)}, new_one),
        AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 2, new_one, {}), AEM_STATUS_NOT_SUPPORTED);
    EXPECT_TRUE(b.sent.empty());
    EXPECT_EQ(b.applied.size(), size_t{2});
    // Only removed: told as a REMOVE alone.
    EXPECT_EQ(
        b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 1, {}, std::vector{m(0, 1, 0, 1)}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.notified(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, MAC_A), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_A), 0);

    // An output port's own change, by the output rule, through the same hook.
    EXPECT_EQ(
        b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, std::vector{m(0, 0, 0), m(0, 1, 0)}, {}),
        AEM_STATUS_SUCCESS);
    EXPECT_TRUE((b.applied_to.back() == std::pair<uint16_t, uint16_t>{DESCRIPTOR_STREAM_PORT_OUTPUT, 0}));
    EXPECT_EQ(
        b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, std::vector{m(0, 0, 1)}, {}), AEM_STATUS_BAD_ARGUMENTS);

    // Under milan13 a controller's lock refuses the entity's own change (Milan v1.3 Section 5.4.2.27).
    b.lock_for_b();
    EXPECT_EQ(b.aem.apply_local_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 1, {}, new_one), AEM_STATUS_ENTITY_LOCKED);
    EXPECT_EQ(b.get_map(1, 0).mappings.size(), size_t{99});
}

// IEEE 1722.1-2021 Clause 7.5.2: a hook's local change, told to every controller, leaves the
// command it runs under still leaving its own controller out of its notification.
TEST(nanoavb_audio_map, a_local_change_from_a_hook_keeps_the_commands_requester)
{
    Bench b;
    b.model.aem = &b.aem;
    b.model.added_on_set = {m(0, 0, 0)};
    std::array<uint8_t, 6> const set_control{0x00, DESCRIPTOR_CONTROL, 0x00, 0x00, 0x01, 0x02};
    EXPECT_EQ(b.command(CONTROLLER_A, MAC_A, AEM_COMMAND_SET_CONTROL, set_control).header.status(), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_A), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_ADD_AUDIO_MAPPINGS, MAC_B), 1);
    EXPECT_EQ(b.notified(AEM_COMMAND_SET_CONTROL, MAC_A), 0);
    EXPECT_EQ(b.notified(AEM_COMMAND_SET_CONTROL, MAC_B), 1);
}

// The mappings belong to the configuration's ports: a switch forgets them, a refused one does not.
TEST(nanoavb_audio_map, a_configuration_switch_forgets_the_mappings)
{
    Bench b;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0)}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0)}, CONTROLLER_A, DESCRIPTOR_STREAM_PORT_OUTPUT), AEM_STATUS_SUCCESS);
    std::array<uint8_t, AemSetConfigurationPayload::LENGTH> to_1{};
    span_store(to_1, AemSetConfigurationPayload{.reserved = uint16_t{0}, .configuration_index = uint16_t{1}});
    // No hook: the switch is refused and the mappings stay.
    EXPECT_EQ(b.command(CONTROLLER_A, MAC_A, AEM_COMMAND_SET_CONFIGURATION, to_1).header.status(), AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(b.maps->size(), size_t{2});
    b.aem.set_on_configuration_changed([](uint16_t) { return AEM_STATUS_SUCCESS; });
    EXPECT_EQ(b.command(CONTROLLER_A, MAC_A, AEM_COMMAND_SET_CONFIGURATION, to_1).header.status(), AEM_STATUS_SUCCESS);
    EXPECT_TRUE(b.get_map(0, 0).mappings.empty());
    EXPECT_TRUE(b.get_map(0, 0, DESCRIPTOR_STREAM_PORT_OUTPUT).mappings.empty());
    EXPECT_EQ(b.maps->size(), size_t{0});
}

// Milan v1.3 Section 5.4.2.7: a SET_STREAM_FORMAT that leaves a channel a held mapping names is
// BAD_ARGUMENTS; so is one that moves the stream off its unit's rate (the rule of Section
// 5.4.2.27); a format that keeps both is accepted.
TEST(nanoavb_audio_map, a_stream_format_that_breaks_a_held_mapping_is_refused)
{
    Bench b;
    constexpr uint64_t AAF_2CH_48K = 0x0205022000806000ULL;
    constexpr uint64_t AAF_8CH_48K = 0x0205022002006000ULL;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 3, 0)}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.set_input_format(0, AAF_2CH_48K), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(b.set_input_format(0, AAF_8CH_96K), AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(b.model.input_formats[0], AAF_4CH_48K);
    EXPECT_EQ(b.set_input_format(0, AAF_8CH_48K), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.model.input_formats[0], AAF_8CH_48K);
    EXPECT_EQ(b.set_input_format(1, AAF_2CH_48K), AEM_STATUS_SUCCESS);  // a stream nothing maps
    EXPECT_TRUE(b.aem.mappings_hold());
    // Once the mapping is gone the format is free.
    EXPECT_EQ(b.mappings(false, 0, {m(0, 3, 0)}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.set_input_format(0, AAF_2CH_48K), AEM_STATUS_SUCCESS);
}

// Milan v1.3 Section 5.4.2.13: a SET_SAMPLING_RATE to a rate a held mapping's stream does not run
// at, on a port without the SRC bits, is NOT_SUPPORTED; the entity's own change the same.
TEST(nanoavb_audio_map, a_rate_that_breaks_a_held_mapping_is_refused)
{
    Bench b;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0)}), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.set_unit_rate(96000), AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(b.model.unit_rate, 48000U);
    std::array<uint8_t, AemSamplingRatePayload::LENGTH> local{};
    span_store(
        local, AemSamplingRatePayload{.descriptor_type = DESCRIPTOR_AUDIO_UNIT, .descriptor_index = 0, .sampling_rate = 96000U});
    EXPECT_EQ(b.aem.apply_local_descriptor_value(AEM_COMMAND_SET_SAMPLING_RATE, local), AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(b.model.unit_rate, 48000U);
    EXPECT_TRUE(b.aem.mappings_hold());

    // On a rate-converting port the mapping holds at any rate.
    b.model.port0_flags = PORT_FLAG_ASYNC_SAMPLE_RATE_CONV;
    EXPECT_EQ(b.set_unit_rate(96000), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.model.unit_rate, 96000U);
    EXPECT_TRUE(b.aem.mappings_hold());
    b.model.port0_flags = 0;
    EXPECT_FALSE(b.aem.mappings_hold());  // what the check would have let through
}

// An entity whose rate hook moves the streams with their unit leaves no mapping at another rate:
// told so, the handler does not refuse a rate for the mappings held (Section 5.4.2.13 says "may").
TEST(nanoavb_audio_map, an_entity_whose_streams_follow_their_unit_is_not_refused_a_rate)
{
    Bench b;
    EXPECT_EQ(b.mappings(true, 0, {m(0, 0, 0)}), AEM_STATUS_SUCCESS);
    b.aem.set_streams_follow_unit_rate(true);
    EXPECT_EQ(b.set_unit_rate(96000), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.model.unit_rate, 96000U);
    b.aem.set_streams_follow_unit_rate(false);
    EXPECT_EQ(b.set_unit_rate(48000), AEM_STATUS_SUCCESS);  // back at the rate the mapped stream runs at
    EXPECT_EQ(b.set_unit_rate(96000), AEM_STATUS_NOT_SUPPORTED);
}

// What an entity's data plane counts a mapping's cluster channel by: the size of each cluster of
// the port, in cluster order.
TEST(nanoavb_audio_map, a_ports_cluster_sizes_are_told_in_cluster_order)
{
    Bench b;
    auto const four = b.aem.port_cluster_channels(DESCRIPTOR_STREAM_PORT_INPUT, 0);
    EXPECT_TRUE(four.has_value() && std::ranges::equal(*four, std::array<uint16_t, 4>{1, 1, 1, 1}));
    auto const wide = b.aem.port_cluster_channels(DESCRIPTOR_STREAM_PORT_INPUT, 1);
    EXPECT_TRUE(wide.has_value() && std::ranges::equal(*wide, std::array<uint16_t, 1>{200}));
    auto const out = b.aem.port_cluster_channels(DESCRIPTOR_STREAM_PORT_OUTPUT, 0);
    EXPECT_TRUE(out.has_value() && (out->size() == 2));
    // A port the model has not, and a descriptor that is no stream port.
    EXPECT_FALSE(b.aem.port_cluster_channels(DESCRIPTOR_STREAM_PORT_INPUT, 3).has_value());
    EXPECT_FALSE(b.aem.port_cluster_channels(DESCRIPTOR_AUDIO_UNIT, 0).has_value());
    EXPECT_FALSE(b.aem.port_cluster_channels(DESCRIPTOR_STREAM_INPUT, 0).has_value());
}

// A port whose cluster range runs past the last 16-bit descriptor index is no port to map: its
// second cluster is not AUDIO_CLUSTER 0.
TEST(nanoavb_audio_map, a_port_whose_clusters_run_past_the_last_index_is_refused)
{
    Bench b;
    b.model.input_1_base_cluster = 0xFFFF;
    b.model.input_1_clusters = 2;
    EXPECT_FALSE(b.aem.port_cluster_channels(DESCRIPTOR_STREAM_PORT_INPUT, 1).has_value());
    b.model.input_1_clusters = 1;  // the last index alone is a range that fits
    EXPECT_TRUE(b.aem.port_cluster_channels(DESCRIPTOR_STREAM_PORT_INPUT, 1).has_value());
}

// IEEE 1722.1-2021 7.2.19 and Milan v1.3 Section 5.4.2.27: an input port holds at most one
// mapping per cluster channel, an output port one per channel of each STREAM_OUTPUT. The room a
// store needs is theirs, over the ports with dynamic mappings: input 0's 4 channels and input 1's
// 200 (input 2 has an AUDIO_MAP), output 0's 8 + 200 + 8 stream channels (the most of each
// stream's formats). The largest port is output 0.
TEST(nanoavb_audio_map, the_room_is_what_the_models_dynamic_ports_hold)
{
    Bench b;
    EXPECT_EQ(b.aem.dynamic_mapping_room(), (DynamicAudioMapRoom{.total = 4 + 200 + 216, .port = 216}));
}

// A SET_CONFIGURATION must find the store's room enough, so the room is that of the configuration
// that needs the most: here configuration 1's wide cluster has 300 channels to configuration 0's 200.
// The current configuration is as it was afterwards.
TEST(nanoavb_audio_map, the_room_is_that_of_the_configuration_that_needs_the_most)
{
    Bench b;
    b.model.second_configuration_wide = 300;
    EXPECT_EQ(b.aem.dynamic_mapping_room(), (DynamicAudioMapRoom{.total = 4 + 300 + 216, .port = 300}));
    EXPECT_EQ(b.aem.current_configuration(), uint16_t{0});
    b.model.second_configuration_wide = 100;
    EXPECT_EQ(b.aem.dynamic_mapping_room(), (DynamicAudioMapRoom{.total = 4 + 200 + 216, .port = 216}));
}

// Milan v1.3 8.3.2.3.6: with redundant peers an input's cluster channel holds a peer's mapping beside
// its own, so an input port's room is twice its channels.
TEST(nanoavb_audio_map, an_input_port_whose_streams_have_peers_has_room_for_each_peers_mapping)
{
    Bench b;
    b.model.input_peers = true;
    EXPECT_EQ(b.aem.dynamic_mapping_room(), (DynamicAudioMapRoom{.total = 8 + 400 + 216, .port = 400}));
}

// A store of the model's room takes every channel of every dynamic port mapped, and is then full: a
// further mapping names a channel already mapped, which is BAD_ARGUMENTS, so no valid set needs more.
// The output port converts rates and STREAM_OUTPUT 0 is at its widest format, so each output stream
// channel the room counts can be mapped.
TEST(nanoavb_audio_map, a_store_of_the_models_room_holds_every_port_full)
{
    Bench b;
    b.model.output_flags = PORT_FLAG_ASYNC_SAMPLE_RATE_CONV;
    b.model.output_formats[0] = AAF_8CH_96K;
    auto const room = b.aem.dynamic_mapping_room();
    DynamicAudioMaps sized{room};
    b.aem.set_dynamic_audio_maps(&sized);
    std::vector<DynamicAudioMapping> input0;
    std::vector<DynamicAudioMapping> input1;
    std::vector<DynamicAudioMapping> output0;
    for (uint16_t ch = 0; ch < 4; ++ch) {
        input0.push_back(m(0, ch, ch));
    }
    for (uint16_t ch = 0; ch < 200; ++ch) {
        input1.push_back(m(0, static_cast<uint16_t>(ch % 4), 0, ch));
    }
    for (uint16_t const stream : {uint16_t{0}, uint16_t{1}, uint16_t{2}}) {
        uint16_t const channels = stream == 1 ? 200 : 8;
        for (uint16_t ch = 0; ch < channels; ++ch) {
            output0.push_back(m(stream, ch, 0));
        }
    }
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 0, input0), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, 1, input1), AEM_STATUS_SUCCESS);
    EXPECT_EQ(b.aem.seed_audio_mappings(DESCRIPTOR_STREAM_PORT_OUTPUT, 0, output0), AEM_STATUS_SUCCESS);
    EXPECT_EQ(sized.size(), room.total);
    EXPECT_EQ(b.mappings(true, 0, {m(0, 1, 0)}), AEM_STATUS_BAD_ARGUMENTS);  // cluster 0's channel is taken
    EXPECT_EQ(sized.size(), room.total);
}

TEST_MAIN(statusbar_nanoavb, nanoavb_audio_map_test)
