// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for derive_aem_symbols: the §6.3 rules — ownership-tree walk,
// per-control_type ordinals, block scoping, orphan flagging — and the
// stability property the rules exist for: additive change does not
// renumber unrelated symbols.

#include "statusbar/nanoavb/nanoavb_aem_symbols.hpp"

#include "statusbar/atdecc/atdecc_aem_control_types.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_jdks.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc::aem;
using namespace statusbar::nanoavb;

namespace {

struct TestModel
{
    std::vector<AemRawDescriptor> descriptors;
    std::vector<ieee::Eui64> control_types;         // unit-owned, in index order from 0
    std::vector<ieee::Eui64> config_control_types;  // configuration-owned, indexed after the unit's
    std::uint16_t stream_input_ports = 0;           // STREAM_PORT_INPUT descriptors the unit owns from 0
    std::uint16_t mixers = 0;                       // MIXER descriptors the unit owns from 0
    std::uint16_t matrices = 0;                     // MATRIX descriptors the unit owns from 0

    void finish()
    {
        DescriptorEntity e;
        add(DESCRIPTOR_ENTITY, 0, make_const_span(e));
        DescriptorConfiguration cfg;
        (void)cfg.push_descriptor_count({.descriptor_type = DESCRIPTOR_AUDIO_UNIT, .count = 1});
        if (!config_control_types.empty()) {
            (void)cfg.push_descriptor_count(
                {.descriptor_type = DESCRIPTOR_CONTROL, .count = std::uint16_t(config_control_types.size())});
        }
        add(DESCRIPTOR_CONFIGURATION, 0, make_const_span(cfg).first(cfg.wire_size()));

        DescriptorAudioUnit unit;
        unit.number_of_controls = std::uint16_t(control_types.size());
        unit.base_control = 0;
        unit.number_of_control_blocks = 1;
        unit.base_control_block = 0;
        unit.number_of_stream_input_ports = stream_input_ports;
        unit.base_stream_input_port = 0;
        unit.number_of_mixers = mixers;
        unit.base_mixer = 0;
        unit.number_of_matrices = matrices;
        unit.base_matrix = 0;
        add(DESCRIPTOR_AUDIO_UNIT, 0, make_const_span(unit).first(unit.wire_size()));

        // One block over the first two unit controls; the rest are unit-level.
        DescriptorControlBlock block;
        block.base_control = 0;
        block.number_of_controls = std::uint16_t(std::min<std::size_t>(2, control_types.size()));
        add(DESCRIPTOR_CONTROL_BLOCK, 0, make_const_span(block));

        std::uint16_t index = 0;
        for (auto const& type : control_types) {
            add_control(index++, type);
        }
        for (auto const& type : config_control_types) {
            add_control(index++, type);
        }
    }

    void add_control(std::uint16_t index, ieee::Eui64 const& type)
    {
        DescriptorControl c;
        c.descriptor_index = index;
        c.control_type = type;
        c.control_value_type = CONTROL_LINEAR_FLOAT;
        c.number_of_values = 1;
        add(DESCRIPTOR_CONTROL, index, make_const_span(c).first(c.wire_size()));
    }

    /// MATRIX @p index of control type @p type, with the MATRIX_SIGNALs
    /// [@p base_source, @p base_source + @p sources).
    void add_matrix(std::uint16_t index, ieee::Eui64 const& type, std::uint16_t base_source, std::uint16_t sources)
    {
        DescriptorMatrix matrix;
        matrix.descriptor_index = index;
        matrix.control_type = type;
        matrix.base_source = base_source;
        matrix.number_of_sources = sources;
        add(DESCRIPTOR_MATRIX, index, make_const_span(matrix));
    }

    void add_matrix_signals(std::uint16_t count)
    {
        for (std::uint16_t i = 0; i < count; ++i) {
            DescriptorMatrixSignal signal;
            signal.descriptor_index = i;
            add(DESCRIPTOR_MATRIX_SIGNAL, i, make_const_span(signal));
        }
    }

    void add(std::uint16_t type, std::uint16_t index, std::span<std::uint8_t const> bytes)
    {
        descriptors.push_back({0, type, index, {bytes.begin(), bytes.end()}});
    }
};

std::map<std::uint16_t, std::string> control_symbols(std::vector<AemSymbol> const& symbols)
{
    std::map<std::uint16_t, std::string> out;
    for (auto const& s : symbols) {
        if (s.descriptor_type == DESCRIPTOR_CONTROL) {
            out[s.descriptor_index] = s.symbol;
        }
    }
    return out;
}

/// The symbols of the descriptors of @p type, in index order.
std::vector<std::string> symbols_of(std::vector<AemSymbol> const& symbols, std::uint16_t type)
{
    std::map<std::uint16_t, std::string> by_index;
    for (auto const& s : symbols) {
        if (s.descriptor_type == type) {
            by_index[s.descriptor_index] = s.symbol;
        }
    }
    std::vector<std::string> out;
    for (auto const& [index, symbol] : by_index) {
        out.push_back(symbol);
    }
    return out;
}

AemSymbol const* find_symbol(std::vector<AemSymbol> const& symbols, std::uint16_t type, std::uint16_t index)
{
    for (auto const& s : symbols) {
        if ((s.descriptor_type == type) && (s.descriptor_index == index)) {
            return &s;
        }
    }
    return nullptr;
}

}  // namespace

TEST(aem_symbols, ownership_walk_with_type_ordinals)
{
    TestModel m;
    m.control_types = {CONTROL_TYPE_GAIN, CONTROL_TYPE_MUTE, CONTROL_TYPE_GAIN, CONTROL_TYPE_GAIN, CONTROL_TYPE_DELAY};
    m.finish();

    auto symbols = derive_aem_symbols(m.descriptors);
    auto ctl = control_symbols(symbols);

    // Block scope covers controls 0-1; unit scope the rest, with per-type
    // ordinals (two unit-level gains, one delay).
    EXPECT_TRUE(ctl[0] == "cfg0/au0/cb0/ctl:gain/0");
    EXPECT_TRUE(ctl[1] == "cfg0/au0/cb0/ctl:mute/0");
    EXPECT_TRUE(ctl[2] == "cfg0/au0/ctl:gain/0");
    EXPECT_TRUE(ctl[3] == "cfg0/au0/ctl:gain/1");
    EXPECT_TRUE(ctl[4] == "cfg0/au0/ctl:delay/0");

    for (auto const& s : symbols) {
        EXPECT_FALSE(s.orphan);
    }
}

TEST(aem_symbols, additive_change_does_not_renumber)
{
    TestModel before;
    before.control_types = {CONTROL_TYPE_GAIN, CONTROL_TYPE_MUTE, CONTROL_TYPE_GAIN, CONTROL_TYPE_GAIN};
    before.finish();

    // The next model revision inserts a DELAY control *between* the gains
    // (indexes shift). Rule 3: gains keep their per-type ordinals.
    TestModel after;
    after.control_types = {CONTROL_TYPE_GAIN, CONTROL_TYPE_MUTE, CONTROL_TYPE_GAIN, CONTROL_TYPE_DELAY, CONTROL_TYPE_GAIN};
    after.finish();

    auto a = control_symbols(derive_aem_symbols(before.descriptors));
    auto b = control_symbols(derive_aem_symbols(after.descriptors));

    EXPECT_TRUE(a[2] == "cfg0/au0/ctl:gain/0");
    EXPECT_TRUE(b[2] == "cfg0/au0/ctl:gain/0");  // unchanged
    EXPECT_TRUE(a[3] == "cfg0/au0/ctl:gain/1");
    EXPECT_TRUE(b[4] == "cfg0/au0/ctl:gain/1");  // same symbol, shifted index
    EXPECT_TRUE(b[3] == "cfg0/au0/ctl:delay/0");
}

TEST(aem_symbols, orphans_flagged_config_types_enumerated)
{
    TestModel m;
    m.control_types = {CONTROL_TYPE_GAIN};
    m.finish();
    // A control no owner references and the configuration does not
    // declare, and a config-level AVB_INTERFACE.
    m.add_control(9, CONTROL_TYPE_GAIN);
    DescriptorAvbInterface iface;
    m.add(DESCRIPTOR_AVB_INTERFACE, 0, make_const_span(iface));

    auto symbols = derive_aem_symbols(m.descriptors);
    bool saw_orphan = false, saw_iface = false;
    for (auto const& s : symbols) {
        if ((s.descriptor_type == DESCRIPTOR_CONTROL) && (s.descriptor_index == 9)) {
            saw_orphan = true;
            EXPECT_TRUE(s.orphan);
            EXPECT_TRUE(s.symbol == "orphan/001a/9");
        }
        if (s.descriptor_type == DESCRIPTOR_AVB_INTERFACE) {
            saw_iface = true;
            EXPECT_FALSE(s.orphan);
            EXPECT_TRUE(s.symbol == "cfg0/avbif0");
        }
    }
    EXPECT_TRUE(saw_orphan);
    EXPECT_TRUE(saw_iface);
}

TEST(aem_symbols, configuration_controls_claim_by_declared_count)
{
    // The venue shape (Meyer Q1 / RZ): an AUDIO_UNIT with no controls of
    // its own and the configuration declaring every CONTROL as top level
    // — Milan IDENTIFY plus vendor chassis controls.
    TestModel m;
    m.config_control_types = {CONTROL_TYPE_IDENTIFY, CONTROL_TYPE_GAIN, CONTROL_TYPE_ENABLE, CONTROL_TYPE_GAIN};
    m.finish();

    auto symbols = derive_aem_symbols(m.descriptors);
    auto ctl = control_symbols(symbols);
    EXPECT_TRUE(ctl[0] == "cfg0/ctl:identify/0");
    EXPECT_TRUE(ctl[1] == "cfg0/ctl:gain/0");
    EXPECT_TRUE(ctl[2] == "cfg0/ctl:enable/0");
    EXPECT_TRUE(ctl[3] == "cfg0/ctl:gain/1");
    for (auto const& s : symbols) {
        EXPECT_FALSE(s.orphan);
    }
}

TEST(aem_symbols, configuration_controls_are_the_unreached_ones_up_to_the_count)
{
    // Unit-owned controls 0-2 and two declared top-level controls (3, 4):
    // the declared count picks the unreached controls in index order and
    // never re-claims a unit's. Control 9 is beyond the count: orphan.
    TestModel m;
    m.control_types = {CONTROL_TYPE_GAIN, CONTROL_TYPE_MUTE, CONTROL_TYPE_GAIN};
    m.config_control_types = {CONTROL_TYPE_IDENTIFY, CONTROL_TYPE_GAIN};
    m.finish();
    m.add_control(9, CONTROL_TYPE_GAIN);

    auto symbols = derive_aem_symbols(m.descriptors);
    auto ctl = control_symbols(symbols);
    EXPECT_TRUE(ctl[2] == "cfg0/au0/ctl:gain/0");
    EXPECT_TRUE(ctl[3] == "cfg0/ctl:identify/0");
    EXPECT_TRUE(ctl[4] == "cfg0/ctl:gain/0");
    EXPECT_TRUE(ctl[9] == "orphan/001a/9");
    auto const* stray = find_symbol(symbols, DESCRIPTOR_CONTROL, 9);
    EXPECT_TRUE((stray != nullptr) && stray->orphan);
    auto const* top = find_symbol(symbols, DESCRIPTOR_CONTROL, 3);
    EXPECT_TRUE((top != nullptr) && (!top->orphan));
}

TEST(aem_symbols, jack_interface_and_ptp_controls_scope_under_their_owner)
{
    TestModel m;
    m.control_types = {CONTROL_TYPE_GAIN};
    m.finish();
    m.add_control(5, CONTROL_TYPE_GAIN);
    m.add_control(6, CONTROL_TYPE_MUTE);
    m.add_control(7, CONTROL_TYPE_MUTE);
    m.add_control(8, CONTROL_TYPE_ENABLE);

    DescriptorJack jack;
    jack.descriptor_type = DESCRIPTOR_JACK_INPUT;
    jack.number_of_controls = 1;
    jack.base_control = 5;
    m.add(DESCRIPTOR_JACK_INPUT, 0, make_const_span(jack));

    // A 2021 interface (102 bytes) owns control 6; a 2013 payload stops at
    // 98 bytes and must claim nothing even when the bytes that would hold
    // its control range are absent.
    DescriptorAvbInterface iface;
    iface.number_of_controls = 1;
    iface.base_control = 6;
    m.add(DESCRIPTOR_AVB_INTERFACE, 0, make_const_span(iface));
    DescriptorAvbInterface legacy;
    legacy.number_of_controls = 1;
    legacy.base_control = 7;
    m.add(DESCRIPTOR_AVB_INTERFACE, 1, make_const_span(legacy).first(DescriptorAvbInterface::MINIMUM_LENGTH));

    DescriptorPtpInstance ptp;
    ptp.number_of_controls = 1;
    ptp.base_control = 8;
    m.add(DESCRIPTOR_PTP_INSTANCE, 0, make_const_span(ptp));

    auto symbols = derive_aem_symbols(m.descriptors);
    auto ctl = control_symbols(symbols);
    EXPECT_TRUE(ctl[5] == "cfg0/jackin0/ctl:gain/0");
    EXPECT_TRUE(ctl[6] == "cfg0/avbif0/ctl:mute/0");
    EXPECT_TRUE(ctl[7] == "orphan/001a/7");
    EXPECT_TRUE(ctl[8] == "cfg0/ptpinst0/ctl:enable/0");
    auto const* ptp_symbol = find_symbol(symbols, DESCRIPTOR_PTP_INSTANCE, 0);
    EXPECT_TRUE((ptp_symbol != nullptr) && (ptp_symbol->symbol == "cfg0/ptpinst0"));
}

TEST(aem_symbols, ports_clusters_maps_and_mixers_walk_under_the_unit)
{
    TestModel m;
    m.control_types = {CONTROL_TYPE_GAIN};
    m.stream_input_ports = 1;
    m.mixers = 2;
    m.finish();
    m.add_control(5, CONTROL_TYPE_GAIN);

    DescriptorStreamPort port;
    port.descriptor_type = DESCRIPTOR_STREAM_PORT_INPUT;
    port.number_of_controls = 1;
    port.base_control = 5;
    port.number_of_clusters = 2;
    port.base_cluster = 0;
    port.number_of_maps = 1;
    port.base_map = 0;
    m.add(DESCRIPTOR_STREAM_PORT_INPUT, 0, make_const_span(port));
    // A second input port no unit reaches.
    m.add(DESCRIPTOR_STREAM_PORT_INPUT, 7, make_const_span(port));

    DescriptorAudioCluster cluster;
    m.add(DESCRIPTOR_AUDIO_CLUSTER, 0, make_const_span(cluster));
    m.add(DESCRIPTOR_AUDIO_CLUSTER, 1, make_const_span(cluster));
    DescriptorAudioMap map;
    m.add(DESCRIPTOR_AUDIO_MAP, 0, make_const_span(map).first(map.wire_size()));
    DescriptorMixer mixer;
    m.add(DESCRIPTOR_MIXER, 0, make_const_span(mixer));
    m.add(DESCRIPTOR_MIXER, 1, make_const_span(mixer));

    auto symbols = derive_aem_symbols(m.descriptors);
    auto expect = [&](std::uint16_t type, std::uint16_t index, std::string const& symbol, bool orphan) {
        auto const* s = find_symbol(symbols, type, index);
        EXPECT_TRUE(s != nullptr);
        if (s != nullptr) {
            EXPECT_TRUE(s->symbol == symbol);
            EXPECT_EQ(s->orphan, orphan);
        }
    };
    expect(DESCRIPTOR_STREAM_PORT_INPUT, 0, "cfg0/au0/spin0", false);
    expect(DESCRIPTOR_CONTROL, 5, "cfg0/au0/spin0/ctl:gain/0", false);
    expect(DESCRIPTOR_AUDIO_CLUSTER, 1, "cfg0/au0/spin0/clus1", false);
    expect(DESCRIPTOR_AUDIO_MAP, 0, "cfg0/au0/spin0/map0", false);
    expect(DESCRIPTOR_MIXER, 1, "cfg0/au0/mix1", false);
    expect(DESCRIPTOR_STREAM_PORT_INPUT, 7, "orphan/000e/7", true);
}

// A unit whose ranges run past the last 16-bit descriptor index names nothing in them: the indexes
// do not come round to 0 and take descriptors that are another owner's.
TEST(aem_symbols, a_range_that_runs_past_the_last_index_claims_nothing)
{
    TestModel m;
    DescriptorEntity e;
    m.add(DESCRIPTOR_ENTITY, 0, make_const_span(e));
    DescriptorConfiguration cfg;
    (void)cfg.push_descriptor_count({.descriptor_type = DESCRIPTOR_AUDIO_UNIT, .count = 1});
    (void)cfg.push_descriptor_count({.descriptor_type = DESCRIPTOR_CONTROL, .count = 1});
    m.add(DESCRIPTOR_CONFIGURATION, 0, make_const_span(cfg).first(cfg.wire_size()));
    DescriptorAudioUnit unit;
    unit.number_of_controls = 2;
    unit.base_control = 0xFFFF;
    unit.number_of_control_blocks = 2;
    unit.base_control_block = 0xFFFF;
    unit.number_of_stream_input_ports = 2;
    unit.base_stream_input_port = 0xFFFF;
    unit.number_of_mixers = 2;
    unit.base_mixer = 0xFFFF;
    unit.number_of_matrices = 2;
    unit.base_matrix = 0xFFFF;
    m.add(DESCRIPTOR_AUDIO_UNIT, 0, make_const_span(unit).first(unit.wire_size()));
    m.add_control(0, CONTROL_TYPE_GAIN);  // the configuration's own
    DescriptorControlBlock block;
    m.add(DESCRIPTOR_CONTROL_BLOCK, 0, make_const_span(block));
    DescriptorStreamPort port;
    m.add(DESCRIPTOR_STREAM_PORT_INPUT, 0, make_const_span(port));
    DescriptorMixer mixer;
    m.add(DESCRIPTOR_MIXER, 0, make_const_span(mixer));
    DescriptorMatrix matrix;
    m.add(DESCRIPTOR_MATRIX, 0, make_const_span(matrix));

    auto symbols = derive_aem_symbols(m.descriptors);
    auto symbol_of = [&](std::uint16_t type) {
        auto const* s = find_symbol(symbols, type, 0);
        return s != nullptr ? s->symbol : std::string{};
    };
    EXPECT_TRUE(symbol_of(DESCRIPTOR_CONTROL) == "cfg0/ctl:gain/0");
    EXPECT_TRUE(symbol_of(DESCRIPTOR_CONTROL_BLOCK) == "orphan/0025/0");
    EXPECT_TRUE(symbol_of(DESCRIPTOR_STREAM_PORT_INPUT) == "orphan/000e/0");
    EXPECT_TRUE(symbol_of(DESCRIPTOR_MIXER) == "orphan/001c/0");
    EXPECT_TRUE(symbol_of(DESCRIPTOR_MATRIX) == "orphan/001d/0");
}

// The same for the ranges a stream port and a matrix name.
TEST(aem_symbols, a_ports_or_a_matrixs_range_past_the_last_index_claims_nothing)
{
    TestModel m;
    m.stream_input_ports = 1;
    m.finish();
    DescriptorStreamPort port;
    port.descriptor_type = DESCRIPTOR_STREAM_PORT_INPUT;
    port.number_of_clusters = 2;
    port.base_cluster = 0xFFFF;
    port.number_of_maps = 2;
    port.base_map = 0xFFFF;
    m.add(DESCRIPTOR_STREAM_PORT_INPUT, 0, make_const_span(port));
    DescriptorAudioCluster cluster;
    m.add(DESCRIPTOR_AUDIO_CLUSTER, 0, make_const_span(cluster));
    DescriptorAudioMap map;
    m.add(DESCRIPTOR_AUDIO_MAP, 0, make_const_span(map).first(map.wire_size()));

    auto symbols = derive_aem_symbols(m.descriptors);
    auto const* cluster_symbol = find_symbol(symbols, DESCRIPTOR_AUDIO_CLUSTER, 0);
    auto const* map_symbol = find_symbol(symbols, DESCRIPTOR_AUDIO_MAP, 0);
    EXPECT_TRUE((cluster_symbol != nullptr) && cluster_symbol->orphan);
    EXPECT_TRUE((map_symbol != nullptr) && map_symbol->orphan);
}

// A unit's matrices are counted for each control type apart, as its controls
// are.
TEST(aem_symbols, a_units_matrices_are_numbered_by_control_type)
{
    TestModel m;
    m.matrices = 4;
    m.finish();
    m.add_matrix(0, CONTROL_TYPE_GAIN, 0, 0);
    m.add_matrix(1, CONTROL_TYPE_MUTE, 0, 0);
    m.add_matrix(2, CONTROL_TYPE_GAIN, 0, 0);
    m.add_matrix(3, CONTROL_TYPE_MUTE, 0, 0);
    std::vector<std::string> const expected{"cfg0/au0/mx:gain/0", "cfg0/au0/mx:mute/0", "cfg0/au0/mx:gain/1", "cfg0/au0/mx:mute/1"};
    EXPECT_TRUE(symbols_of(derive_aem_symbols(m.descriptors), DESCRIPTOR_MATRIX) == expected);
}

// The unit says it has a matrix the model does not hold: the ones after it
// are numbered as if it were not named.
TEST(aem_symbols, a_matrix_that_is_missing_uses_up_no_number)
{
    TestModel m;
    m.matrices = 3;
    m.finish();
    m.add_matrix(0, CONTROL_TYPE_GAIN, 0, 1);
    m.add_matrix(2, CONTROL_TYPE_GAIN, 1, 1);
    m.add_matrix_signals(2);
    auto const symbols = derive_aem_symbols(m.descriptors);
    EXPECT_TRUE(symbols_of(symbols, DESCRIPTOR_MATRIX) == std::vector<std::string>({"cfg0/au0/mx:gain/0", "cfg0/au0/mx:gain/1"}));
    EXPECT_TRUE(symbols_of(symbols, DESCRIPTOR_MATRIX_SIGNAL) == std::vector<std::string>({"cfg0/au0/mxsig0", "cfg0/au0/mxsig1"}));
}

// The unit's matrix signals are numbered through all of its matrices. Two
// matrices with the same source list name its signals once, and the next
// new signal takes the next number.
TEST(aem_symbols, a_matrix_signal_that_two_matrices_name_is_numbered_once)
{
    TestModel m;
    m.matrices = 3;
    m.finish();
    m.add_matrix(0, CONTROL_TYPE_GAIN, 1, 2);
    m.add_matrix(1, CONTROL_TYPE_MUTE, 1, 2);
    m.add_matrix(2, CONTROL_TYPE_GAIN, 0, 2);
    m.add_matrix_signals(4);
    std::vector<std::string> const expected{"cfg0/au0/mxsig2", "cfg0/au0/mxsig0", "cfg0/au0/mxsig1", "orphan/001e/3"};
    EXPECT_TRUE(symbols_of(derive_aem_symbols(m.descriptors), DESCRIPTOR_MATRIX_SIGNAL) == expected);
}

TEST(aem_symbols, unregistered_vendor_control_types_keep_their_eui64)
{
    // The registry names every unregistered non-standard control_type
    // VENDOR_DEFINED; that is a placeholder, not an identity — two
    // different vendor controls must not share a segment (a reorder
    // would renumber them).
    ieee::Eui64 const erase{0x00, 0x1c, 0xab, 0x00, 0x00, 0x00, 0x00, 0x01};
    ieee::Eui64 const info{0x00, 0x1c, 0xab, 0x00, 0x00, 0x00, 0x00, 0x02};
    TestModel m;
    m.config_control_types = {CONTROL_TYPE_IDENTIFY, erase, info};
    m.finish();

    auto ctl = control_symbols(derive_aem_symbols(m.descriptors));
    EXPECT_TRUE(ctl[0] == "cfg0/ctl:identify/0");
    EXPECT_TRUE(ctl[1] == "cfg0/ctl:001cab0000000001/0");
    EXPECT_TRUE(ctl[2] == "cfg0/ctl:001cab0000000002/0");
}

TEST(aem_symbols, known_vendor_control_types_use_their_registry_name)
{
    // The Q1's configuration-level controls as crawled, plus the JDKS
    // types (a digit in the name must survive the identifier check), and
    // one Meyer value nobody registered.
    ieee::Eui64 const unregistered{0x00, 0x1c, 0xab, 0x00, 0x00, 0x10, 0x00, 0x30};
    TestModel m;
    m.config_control_types = {
        CONTROL_TYPE_IDENTIFY,
        meyer::CONTROL_TYPE_LOGGER,
        meyer::CONTROL_TYPE_ERASE_IDENTITY,
        meyer::CONTROL_TYPE_HARDWARE_INFO,
        atdecc::jdks::CONTROL_LOG_TEXT,
        atdecc::jdks::CONTROL_IPV4_PARAMETERS,
        unregistered,
        meyer::CONTROL_TYPE_LOGGER,
    };
    m.finish();

    auto ctl = control_symbols(derive_aem_symbols(m.descriptors));
    EXPECT_TRUE(ctl[0] == "cfg0/ctl:identify/0");
    EXPECT_TRUE(ctl[1] == "cfg0/ctl:meyer_logger/0");
    EXPECT_TRUE(ctl[2] == "cfg0/ctl:meyer_erase_identity/0");
    EXPECT_TRUE(ctl[3] == "cfg0/ctl:meyer_hardware_info/0");
    EXPECT_TRUE(ctl[4] == "cfg0/ctl:jdks_log_text/0");
    EXPECT_TRUE(ctl[5] == "cfg0/ctl:jdks_ipv4_parameters/0");
    EXPECT_TRUE(ctl[6] == "cfg0/ctl:001cab0000100030/0");
    EXPECT_TRUE(ctl[7] == "cfg0/ctl:meyer_logger/1");
}

TEST(aem_symbols, generator_version_is_current)
{
    // Every refinement above bumps the version so stored tables and
    // project files authored against v1 keep resolving through v1.
    EXPECT_EQ(AEM_SYMBOL_GENERATOR_VERSION, 4U);
}

namespace {

/// A configuration that owns CONTROL 0 (IDENTIFY) and 1 (GAIN) itself and
/// two CONTROL_BLOCKs, each of a GAIN and a MUTE: CONTROL 2 and 3, 4 and 5.
/// No unit. The counts are what the configuration declares.
auto strips_of_a_configuration(std::uint16_t const counted_controls, std::uint16_t const counted_blocks) -> TestModel
{
    TestModel m;
    DescriptorEntity e;
    m.add(DESCRIPTOR_ENTITY, 0, make_const_span(e));
    DescriptorConfiguration cfg;
    (void)cfg.push_descriptor_count({.descriptor_type = DESCRIPTOR_CONTROL, .count = counted_controls});
    (void)cfg.push_descriptor_count({.descriptor_type = DESCRIPTOR_CONTROL_BLOCK, .count = counted_blocks});
    m.add(DESCRIPTOR_CONFIGURATION, 0, make_const_span(cfg).first(cfg.wire_size()));
    std::uint16_t index = 0;
    for (auto const& type :
         {CONTROL_TYPE_IDENTIFY, CONTROL_TYPE_GAIN, CONTROL_TYPE_GAIN, CONTROL_TYPE_MUTE, CONTROL_TYPE_GAIN, CONTROL_TYPE_MUTE}) {
        m.add_control(index++, type);
    }
    for (std::uint16_t b = 0; b < 2; ++b) {
        DescriptorControlBlock block;
        block.base_control = static_cast<std::uint16_t>(2 + 2 * b);
        block.number_of_controls = 2;
        m.add(DESCRIPTOR_CONTROL_BLOCK, b, make_const_span(block));
    }
    return m;
}

}  // namespace

// IEEE 1722.1-2021 7.2.2 has the configuration count the descriptors it owns
// itself. Its control blocks are cfgN/cb<ordinal>, and a block's controls are
// the block's alone: scoped under it, with the configuration's own controls
// beside the blocks.
TEST(aem_symbols, a_configurations_control_blocks_scope_their_controls)
{
    auto const m = strips_of_a_configuration(2, 2);
    auto const symbols = derive_aem_symbols(m.descriptors);
    auto ctl = control_symbols(symbols);
    EXPECT_TRUE(ctl[0] == "cfg0/ctl:identify/0");
    EXPECT_TRUE(ctl[1] == "cfg0/ctl:gain/0");
    EXPECT_TRUE(ctl[2] == "cfg0/cb0/ctl:gain/0");
    EXPECT_TRUE(ctl[3] == "cfg0/cb0/ctl:mute/0");
    EXPECT_TRUE(ctl[4] == "cfg0/cb1/ctl:gain/0");
    EXPECT_TRUE(ctl[5] == "cfg0/cb1/ctl:mute/0");
    for (std::uint16_t b = 0; b < 2; ++b) {
        auto const* block = find_symbol(symbols, DESCRIPTOR_CONTROL_BLOCK, b);
        EXPECT_TRUE((block != nullptr) && (!block->orphan) && (block->symbol == ("cfg0/cb" + std::to_string(b))));
    }
    EXPECT_TRUE(std::ranges::none_of(symbols, [](AemSymbol const& s) { return s.orphan; }));
}

// An entity that counts every CONTROL of the configuration, the blocks' among
// them, names the same descriptors the same way: a control a block names is
// the block's whichever way the entity reads 7.2.2.
TEST(aem_symbols, an_entity_that_counts_the_blocks_controls_too_gets_the_same_symbols)
{
    auto const owned_only = strips_of_a_configuration(2, 2);
    auto const counted_all = strips_of_a_configuration(6, 2);
    EXPECT_TRUE(
        control_symbols(derive_aem_symbols(owned_only.descriptors)) ==
        control_symbols(derive_aem_symbols(counted_all.descriptors)));
}

// A block the configuration does not count and no unit names is reached by
// nothing: it and the controls it alone names are orphans (rule 6).
TEST(aem_symbols, a_control_block_no_owner_counts_is_an_orphan_with_its_controls)
{
    auto const m = strips_of_a_configuration(2, 1);
    auto const symbols = derive_aem_symbols(m.descriptors);
    auto ctl = control_symbols(symbols);
    EXPECT_TRUE(ctl[2] == "cfg0/cb0/ctl:gain/0");
    EXPECT_TRUE(ctl[3] == "cfg0/cb0/ctl:mute/0");
    auto const* second = find_symbol(symbols, DESCRIPTOR_CONTROL_BLOCK, 1);
    EXPECT_TRUE((second != nullptr) && second->orphan);
    for (std::uint16_t index : {std::uint16_t{4}, std::uint16_t{5}}) {
        auto const* control = find_symbol(symbols, DESCRIPTOR_CONTROL, index);
        EXPECT_TRUE((control != nullptr) && control->orphan);
    }
}

//
// Test Runner
//

TEST_MAIN(statusbar_nanoavb, nanoavb_aem_symbols_test)
