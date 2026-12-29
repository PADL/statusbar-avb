// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_aem_symbols.hpp"

#include "statusbar/atdecc/atdecc_aem_control_types.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <cstdio>
#include <map>
#include <tuple>

namespace statusbar::nanoavb {

using namespace statusbar::atdecc::aem;

namespace {

using Key = std::tuple<std::uint16_t, std::uint16_t, std::uint16_t>;  // config, type, index

/// @p count when the descriptors [base, base + count) all have a 16-bit index, else 0: a range
/// that runs past the last index is a damaged descriptor's, and names nothing.
std::uint16_t indexable_count(std::uint16_t base, std::uint16_t count)
{
    return descriptor_range_fits(base, count) ? count : std::uint16_t{0};
}

/// Short segment names for configuration-level descriptor types; anything
/// absent falls back to t<hex>.
std::string type_segment(std::uint16_t type)
{
    switch (type) {
        case DESCRIPTOR_AUDIO_UNIT:
            return "au";
        case DESCRIPTOR_VIDEO_UNIT:
            return "vu";
        case DESCRIPTOR_SENSOR_UNIT:
            return "su";
        case DESCRIPTOR_STREAM_INPUT:
            return "strin";
        case DESCRIPTOR_STREAM_OUTPUT:
            return "strout";
        case DESCRIPTOR_JACK_INPUT:
            return "jackin";
        case DESCRIPTOR_JACK_OUTPUT:
            return "jackout";
        case DESCRIPTOR_AVB_INTERFACE:
            return "avbif";
        case DESCRIPTOR_CLOCK_SOURCE:
            return "clksrc";
        case DESCRIPTOR_CLOCK_DOMAIN:
            return "clkdom";
        case DESCRIPTOR_MEMORY_OBJECT:
            return "memobj";
        case DESCRIPTOR_LOCALE:
            return "locale";
        case DESCRIPTOR_STRINGS:
            return "strings";
        case DESCRIPTOR_TIMING:
            return "timing";
        case DESCRIPTOR_PTP_INSTANCE:
            return "ptpinst";
        case DESCRIPTOR_PTP_PORT:
            return "ptpport";
        default: {
            char buf[8];
            snprintf(buf, sizeof buf, "t%04x", type);
            return buf;
        }
    }
}

/// True when every character of @p name can stand in a symbol segment: a letter, a digit or '_'.
bool only_symbol_characters(std::string_view name)
{
    for (char c : name) {
        if ((!((c >= 'A') && (c <= 'Z'))) && (!((c >= 'a') && (c <= 'z'))) && (!((c >= '0') && (c <= '9'))) && (c != '_')) {
            return false;
        }
    }
    return true;
}

/// @p name with its ASCII capitals made small.
std::string lowercased(std::string_view name)
{
    std::string lowered;
    for (char c : name) {
        lowered.push_back((c >= 'A') && (c <= 'Z') ? char(c - 'A' + 'a') : c);
    }
    return lowered;
}

/// True for the registry's names that identify no control type.
bool names_no_type(std::string const& lowered)
{
    return (lowered == "reserved") || (lowered == "vendor") || (lowered == "vendor_defined") || (lowered == "unknown") ||
        (lowered == "expansion");
}

/// The EUI-64 as 16 hex digits.
std::string hex_segment(ieee::Eui64 const& type)
{
    char buf[20];
    snprintf(buf, sizeof buf, "%016llx", (unsigned long long)type.get());
    return buf;
}

/// A control_type as a symbol segment: the registry name lowercased when
/// it knows the type (Table 7.4 or a known vendor type such as
/// MEYER_FAN_STATUS / JDKS_IPV4_PARAMETERS), else the EUI-64 as 16 hex
/// digits — never a non-identifying placeholder.
std::string control_type_segment(ieee::Eui64 const& type)
{
    auto name = control_type_name(type);
    if (name.empty() || (!only_symbol_characters(name))) {
        return hex_segment(type);
    }
    auto lowered = lowercased(name);
    return names_no_type(lowered) ? hex_segment(type) : lowered;
}

/// The descriptor types only ever reached through an owner's base_x /
/// number_of_x range (rule 6): unreached instances are orphans, whereas
/// every other type is configuration-owned and enumerates per type.
bool owner_reached_only(std::uint16_t type)
{
    switch (type) {
        case DESCRIPTOR_CONTROL:
        case DESCRIPTOR_CONTROL_BLOCK:
        case DESCRIPTOR_SIGNAL_SELECTOR:
        case DESCRIPTOR_MIXER:
        case DESCRIPTOR_MATRIX:
        case DESCRIPTOR_MATRIX_SIGNAL:
        case DESCRIPTOR_STREAM_PORT_INPUT:
        case DESCRIPTOR_STREAM_PORT_OUTPUT:
        case DESCRIPTOR_EXTERNAL_PORT_INPUT:
        case DESCRIPTOR_EXTERNAL_PORT_OUTPUT:
        case DESCRIPTOR_INTERNAL_PORT_INPUT:
        case DESCRIPTOR_INTERNAL_PORT_OUTPUT:
        case DESCRIPTOR_AUDIO_CLUSTER:
        case DESCRIPTOR_VIDEO_CLUSTER:
        case DESCRIPTOR_SENSOR_CLUSTER:
        case DESCRIPTOR_AUDIO_MAP:
        case DESCRIPTOR_VIDEO_MAP:
        case DESCRIPTOR_SENSOR_MAP:
            return true;
        default:
            return false;
    }
}

struct Walker
{
    std::span<AemRawDescriptor const> descriptors;
    std::map<Key, AemRawDescriptor const*> by_key;
    std::map<Key, std::string> symbols;

    AemRawDescriptor const* find(std::uint16_t config, std::uint16_t type, std::uint16_t index) const
    {
        auto it = by_key.find({config, type, index});
        return it == by_key.end() ? nullptr : it->second;
    }

    bool claim(std::uint16_t config, std::uint16_t type, std::uint16_t index, std::string symbol)
    {
        return symbols.emplace(Key{config, type, index}, std::move(symbol)).second;
    }

    /// Controls in [base, base+count) get per-control_type ordinals under
    /// @p owner (§6.3 rule 3).
    void claim_controls(std::uint16_t config, std::string const& owner, std::uint16_t base, std::uint16_t count)
    {
        std::map<std::string, unsigned> ordinals;
        for (std::uint16_t i = 0; i < indexable_count(base, count); ++i) {
            auto index = std::uint16_t(base + i);
            auto const* raw = find(config, DESCRIPTOR_CONTROL, index);
            if ((raw == nullptr) || symbols.contains(Key{config, DESCRIPTOR_CONTROL, index})) {
                continue;
            }
            (void)claim(config, DESCRIPTOR_CONTROL, index, owner + "/ctl:" + type_and_ordinal(*raw, ordinals));
        }
    }

    /// CONTROL_BLOCK @p block_index is @p block_symbol, and the controls it
    /// names are its own, scoped under it.
    void claim_block(
        std::uint16_t config, std::uint16_t block_index, std::string const& block_symbol, AemRawDescriptor const& block_raw)
    {
        (void)claim(config, DESCRIPTOR_CONTROL_BLOCK, block_index, block_symbol);
        DescriptorControlBlock block;
        span_load_padded(block, block_raw.bytes);
        claim_controls(config, block_symbol, block.base_control.get(), block.number_of_controls.get());
    }

    /// The numbers one unit's matrices have used up so far: of each
    /// control type, and of the signals they name.
    struct MatrixOrdinals
    {
        std::map<std::string, unsigned> by_type;
        unsigned signals = 0;
    };

    /// The MATRIX @p raw is "<unit>/mx:<control_type>/<ordinal>", the
    /// ordinal counted among the unit's matrices of that type.
    void claim_matrix(std::uint16_t config, std::string const& unit_symbol, AemRawDescriptor const& raw, MatrixOrdinals& ordinals)
    {
        DescriptorMatrix matrix;
        span_load_padded(matrix, raw.bytes);
        auto const segment = control_type_segment(matrix.control_type);
        auto const ordinal = std::to_string(ordinals.by_type[segment]++);
        (void)claim(config, DESCRIPTOR_MATRIX, raw.descriptor_index, unit_symbol + "/mx:" + segment + "/" + ordinal);
        claim_matrix_signals(config, unit_symbol, matrix, ordinals.signals);
    }

    /// The MATRIX_SIGNALs that @p matrix names are the unit's next ones,
    /// "<unit>/mxsig<ordinal>". Matrices can share a source list: a signal
    /// an earlier one named keeps that symbol and uses up no number.
    void claim_matrix_signals(
        std::uint16_t config, std::string const& unit_symbol, DescriptorMatrix const& matrix, unsigned& ordinal)
    {
        for (std::uint16_t s = 0; s < indexable_count(matrix.base_source.get(), matrix.number_of_sources.get()); ++s) {
            auto const index = std::uint16_t(matrix.base_source.get() + s);
            if (claim(config, DESCRIPTOR_MATRIX_SIGNAL, index, unit_symbol + "/mxsig" + std::to_string(ordinal))) {
                ++ordinal;
            }
        }
    }

    /// Descriptors of @p type in [base, base+count) get "<owner>/<segment><ordinal>".
    void claim_range(
        std::uint16_t config,
        std::string const& owner,
        std::uint16_t type,
        char const* segment,
        std::uint16_t base,
        std::uint16_t count)
    {
        for (std::uint16_t i = 0; i < indexable_count(base, count); ++i) {
            (void)claim(config, type, std::uint16_t(base + i), owner + "/" + segment + std::to_string(i));
        }
    }

    /// A unit's ports of one kind: the port itself, its controls, and (for
    /// stream ports) its clusters and maps. All six port descriptors keep
    /// number_of_controls / base_control at the same offset; the two
    /// STREAM_PORT layouts additionally carry cluster and map ranges.
    void walk_ports(
        std::uint16_t config,
        std::string const& unit_symbol,
        std::uint16_t port_type,
        char const* segment,
        std::uint16_t base,
        std::uint16_t count,
        std::uint16_t cluster_type,
        std::uint16_t map_type)
    {
        for (std::uint16_t p = 0; p < indexable_count(base, count); ++p) {
            auto port_index = std::uint16_t(base + p);
            auto const* raw = find(config, port_type, port_index);
            if (raw == nullptr) {
                continue;
            }
            auto port_symbol = unit_symbol + "/" + segment + std::to_string(p);
            (void)claim(config, port_type, port_index, port_symbol);
            if ((port_type == DESCRIPTOR_STREAM_PORT_INPUT) || (port_type == DESCRIPTOR_STREAM_PORT_OUTPUT)) {
                DescriptorStreamPort port;
                span_load_padded(port, raw->bytes);
                claim_controls(config, port_symbol, port.base_control.get(), port.number_of_controls.get());
                claim_range(config, port_symbol, cluster_type, "clus", port.base_cluster.get(), port.number_of_clusters.get());
                claim_range(config, port_symbol, map_type, "map", port.base_map.get(), port.number_of_maps.get());
            } else {
                DescriptorExternalPort port;  // INTERNAL_PORT shares the control range layout
                span_load_padded(port, raw->bytes);
                claim_controls(config, port_symbol, port.base_control.get(), port.number_of_controls.get());
            }
        }
    }

    /// AUDIO_UNIT, VIDEO_UNIT and SENSOR_UNIT share one ownership layout
    /// (Clause 7.2.3–7.2.5): the walk is the same, only the cluster / map
    /// types under the stream ports differ.
    template <class Unit>
    void walk_unit(
        std::uint16_t config,
        std::string const& cfg_symbol,
        std::uint16_t unit_type,
        std::uint16_t unit_index,
        unsigned unit_ordinal,
        std::uint16_t cluster_type,
        std::uint16_t map_type)
    {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        auto const* raw = find(config, unit_type, unit_index);
        if (raw == nullptr) {
            return;
        }
        auto unit_symbol = cfg_symbol + "/" + type_segment(unit_type) + std::to_string(unit_ordinal);
        (void)claim(config, unit_type, unit_index, unit_symbol);

        Unit unit;
        span_load_padded(unit, raw->bytes);

        // CONTROL_BLOCKs claim their control ranges first, so a control's
        // symbol is scoped to its strip and adding a strip does not
        // renumber another strip's controls.
        for (std::uint16_t b = 0; b < indexable_count(unit.base_control_block.get(), unit.number_of_control_blocks.get()); ++b) {
            auto block_index = std::uint16_t(unit.base_control_block.get() + b);
            auto const* block_raw = find(config, DESCRIPTOR_CONTROL_BLOCK, block_index);
            if (block_raw == nullptr) {
                continue;
            }
            claim_block(config, block_index, unit_symbol + "/cb" + std::to_string(b), *block_raw);
        }

        // Unit-owned controls outside every block.
        claim_controls(config, unit_symbol, unit.base_control.get(), unit.number_of_controls.get());

        walk_ports(
            config,
            unit_symbol,
            DESCRIPTOR_STREAM_PORT_INPUT,
            "spin",
            unit.base_stream_input_port.get(),
            unit.number_of_stream_input_ports.get(),
            cluster_type,
            map_type);
        walk_ports(
            config,
            unit_symbol,
            DESCRIPTOR_STREAM_PORT_OUTPUT,
            "spout",
            unit.base_stream_output_port.get(),
            unit.number_of_stream_output_ports.get(),
            cluster_type,
            map_type);
        walk_ports(
            config,
            unit_symbol,
            DESCRIPTOR_EXTERNAL_PORT_INPUT,
            "extin",
            unit.base_external_input_port.get(),
            unit.number_of_external_input_ports.get(),
            cluster_type,
            map_type);
        walk_ports(
            config,
            unit_symbol,
            DESCRIPTOR_EXTERNAL_PORT_OUTPUT,
            "extout",
            unit.base_external_output_port.get(),
            unit.number_of_external_output_ports.get(),
            cluster_type,
            map_type);
        walk_ports(
            config,
            unit_symbol,
            DESCRIPTOR_INTERNAL_PORT_INPUT,
            "intin",
            unit.base_internal_input_port.get(),
            unit.number_of_internal_input_ports.get(),
            cluster_type,
            map_type);
        walk_ports(
            config,
            unit_symbol,
            DESCRIPTOR_INTERNAL_PORT_OUTPUT,
            "intout",
            unit.base_internal_output_port.get(),
            unit.number_of_internal_output_ports.get(),
            cluster_type,
            map_type);

        claim_range(
            config,
            unit_symbol,
            DESCRIPTOR_SIGNAL_SELECTOR,
            "sel",
            unit.base_signal_selector.get(),
            unit.number_of_signal_selectors.get());
        claim_range(config, unit_symbol, DESCRIPTOR_MIXER, "mix", unit.base_mixer.get(), unit.number_of_mixers.get());

        MatrixOrdinals ordinals;
        for (std::uint16_t m = 0; m < indexable_count(unit.base_matrix.get(), unit.number_of_matrices.get()); ++m) {
            auto const* matrix_raw = find(config, DESCRIPTOR_MATRIX, std::uint16_t(unit.base_matrix.get() + m));
            if (matrix_raw != nullptr) {
                claim_matrix(config, unit_symbol, *matrix_raw, ordinals);
            }
        }
    }

    /// Configuration-level owners of controls: JACKs, 2021 AVB_INTERFACEs
    /// (a 2013 payload stops before the control range and claims nothing)
    /// and PTP_INSTANCEs. Their own symbols are the per-type enumeration.
    void walk_config_owner(std::uint16_t config, std::string const& cfg_symbol, std::uint16_t type, std::uint16_t index)
    {
        auto const* raw = find(config, type, index);
        if (raw == nullptr) {
            return;
        }
        auto owner_symbol = cfg_symbol + "/" + type_segment(type) + std::to_string(index);
        switch (type) {
            case DESCRIPTOR_JACK_INPUT:
            case DESCRIPTOR_JACK_OUTPUT: {
                DescriptorJack jack;
                span_load_padded(jack, raw->bytes);
                claim_controls(config, owner_symbol, jack.base_control.get(), jack.number_of_controls.get());
                break;
            }
            case DESCRIPTOR_AVB_INTERFACE: {
                if (raw->bytes.size() < DescriptorAvbInterface::LENGTH) {
                    break;
                }
                DescriptorAvbInterface iface;
                span_load_padded(iface, raw->bytes);
                claim_controls(config, owner_symbol, iface.base_control.get(), iface.number_of_controls.get());
                break;
            }
            case DESCRIPTOR_PTP_INSTANCE: {
                DescriptorPtpInstance ptp;
                span_load_padded(ptp, raw->bytes);
                claim_controls(config, owner_symbol, ptp.base_control.get(), ptp.number_of_controls.get());
                break;
            }
            default:
                break;
        }
    }

    /// The CONFIGURATION descriptor of @p config, whatever index it was
    /// stored under.
    AemRawDescriptor const* configuration_descriptor(std::uint16_t config) const
    {
        if (auto const* raw = find(config, DESCRIPTOR_CONFIGURATION, config); raw != nullptr) {
            return raw;
        }
        for (auto const& [key, candidate] : by_key) {
            if ((std::get<0>(key) == config) && (std::get<1>(key) == DESCRIPTOR_CONFIGURATION)) {
                return candidate;
            }
        }
        return nullptr;
    }

    /// How many descriptors of @p type the CONFIGURATION's descriptor_counts
    /// declare: the ones it owns directly (Clause 7.2.2).
    std::uint16_t declared_by_configuration(std::uint16_t config, std::uint16_t type) const
    {
        auto const* raw = configuration_descriptor(config);
        if (raw == nullptr) {
            return 0;
        }
        DescriptorConfiguration cfg;
        span_load_padded(cfg, raw->bytes);
        for (auto const& entry : cfg.used_descriptor_counts()) {
            if (entry.descriptor_type.get() == type) {
                return entry.count.get();
            }
        }
        return 0;
    }

    /// Whether @p key is a descriptor of @p type in @p config that no owner
    /// has claimed.
    bool unclaimed(Key const& key, std::uint16_t config, std::uint16_t type) const
    {
        return (std::get<0>(key) == config) && (std::get<1>(key) == type) && (!symbols.contains(key));
    }

    /// The configuration's own CONTROL_BLOCKs. descriptor_counts declares
    /// how many it owns directly but not which indexes, so the first
    /// `count` blocks no unit reached, in index order, are its own; a
    /// block beyond that stays an orphan. Each is cfgN/cb<ordinal> and
    /// claims the controls it names: they are the block's alone, scoped
    /// under it as under a unit's block, whether the entity counts them
    /// with the configuration's own or not.
    void claim_configuration_blocks(std::uint16_t config, std::string const& cfg_symbol)
    {
        std::uint16_t const declared = declared_by_configuration(config, DESCRIPTOR_CONTROL_BLOCK);
        std::uint16_t ordinal = 0;
        for (auto const& [key, block_raw] : by_key) {
            if (ordinal == declared) {
                break;
            }
            if (unclaimed(key, config, DESCRIPTOR_CONTROL_BLOCK)) {
                claim_block(config, std::get<2>(key), cfg_symbol + "/cb" + std::to_string(ordinal), *block_raw);
                ++ordinal;
            }
        }
    }

    /// "<control_type>/<ordinal>" for the CONTROL @p raw, the ordinal
    /// counted in @p ordinals among its siblings of the same type (rule 3).
    static std::string type_and_ordinal(AemRawDescriptor const& raw, std::map<std::string, unsigned>& ordinals)
    {
        DescriptorControl c;
        span_load_padded(c, raw.bytes);
        auto segment = control_type_segment(c.control_type);
        return segment + "/" + std::to_string(ordinals[segment]++);
    }

    /// The configuration's own CONTROLs: descriptor_counts declares how
    /// many it owns directly (Clause 7.2.2) but not which indexes, so the
    /// first `count` controls no owner reached, in index order, are the
    /// configuration's; anything beyond stays an orphan.
    void claim_own_controls(std::uint16_t config, std::string const& cfg_symbol)
    {
        std::uint16_t declared = declared_by_configuration(config, DESCRIPTOR_CONTROL);
        std::map<std::string, unsigned> ordinals;
        for (auto const& [key, control_raw] : by_key) {
            if (declared == 0) {
                break;
            }
            if (unclaimed(key, config, DESCRIPTOR_CONTROL)) {
                auto symbol = cfg_symbol + "/ctl:" + type_and_ordinal(*control_raw, ordinals);
                (void)claim(config, DESCRIPTOR_CONTROL, std::get<2>(key), std::move(symbol));
                --declared;
            }
        }
    }

    /// What the configuration owns directly. Its control blocks come
    /// first, so a control a block names is the block's and what is left
    /// for the configuration's count is its own.
    void claim_configuration_controls(std::uint16_t config, std::string const& cfg_symbol)
    {
        claim_configuration_blocks(config, cfg_symbol);
        claim_own_controls(config, cfg_symbol);
    }

    /// The ENTITY is "entity" and each CONFIGURATION is "cfg<index>".
    void claim_entity_and_configurations()
    {
        for (auto const& [key, raw] : by_key) {
            auto [config, type, index] = key;
            if (type == DESCRIPTOR_ENTITY) {
                (void)claim(config, type, index, "entity");
            } else if (type == DESCRIPTOR_CONFIGURATION) {
                (void)claim(config, type, index, "cfg" + std::to_string(index));
            }
        }
    }

    /// Every unit's tree. A unit's ordinal is its index within the configuration's units of that type.
    void claim_units()
    {
        for (auto const& [key, raw] : by_key) {
            auto [config, type, index] = key;
            auto cfg_symbol = "cfg" + std::to_string(config);
            // ordinal == index within the configuration's units of that type.
            if (type == DESCRIPTOR_AUDIO_UNIT) {
                walk_unit<DescriptorAudioUnit>(
                    config, cfg_symbol, type, index, index, DESCRIPTOR_AUDIO_CLUSTER, DESCRIPTOR_AUDIO_MAP);
            } else if (type == DESCRIPTOR_VIDEO_UNIT) {
                walk_unit<DescriptorVideoUnit>(
                    config, cfg_symbol, type, index, index, DESCRIPTOR_VIDEO_CLUSTER, DESCRIPTOR_VIDEO_MAP);
            } else if (type == DESCRIPTOR_SENSOR_UNIT) {
                walk_unit<DescriptorSensorUnit>(
                    config, cfg_symbol, type, index, index, DESCRIPTOR_SENSOR_CLUSTER, DESCRIPTOR_SENSOR_MAP);
            }
        }
    }

    /// The trees of the owners that sit at configuration level: jacks, AVB interfaces and PTP instances.
    void claim_configuration_owners()
    {
        for (auto const& [key, raw] : by_key) {
            auto [config, type, index] = key;
            if ((type == DESCRIPTOR_JACK_INPUT) || (type == DESCRIPTOR_JACK_OUTPUT) || (type == DESCRIPTOR_AVB_INTERFACE) ||
                (type == DESCRIPTOR_PTP_INSTANCE)) {
                walk_config_owner(config, "cfg" + std::to_string(config), type, index);
            }
        }
    }

    /// Each configuration's own control blocks and controls.
    void claim_controls_of_configurations()
    {
        for (auto const& [key, raw] : by_key) {
            auto [config, type, index] = key;
            if (type == DESCRIPTOR_CONFIGURATION) {
                claim_configuration_controls(config, "cfg" + std::to_string(config));
            }
        }
    }

    /// ENTITY, then per configuration the owned trees (units first, then
    /// the configuration-level owners, then the configuration's own
    /// controls). The remaining configuration-level types get their
    /// (type, index-within-type) ordinal in entry_for().
    void claim_all()
    {
        claim_entity_and_configurations();
        claim_units();
        claim_configuration_owners();
        claim_controls_of_configurations();
    }

    /// The table entry of the descriptor @p key names: the symbol it was
    /// claimed with, else its (type, index-within-type) name under its
    /// configuration, else an orphan's name for a type only an owner reaches.
    AemSymbol entry_for(Key const& key) const
    {
        auto [config, type, index] = key;
        auto it = symbols.find(key);
        AemSymbol entry{config, type, index, {}, false};
        if (it != symbols.end()) {
            entry.symbol = it->second;
        } else if (!owner_reached_only(type)) {
            entry.symbol = "cfg" + std::to_string(config) + "/" + type_segment(type) + std::to_string(index);
        } else {
            char buf[24];
            snprintf(buf, sizeof buf, "orphan/%04x/%u", type, index);
            entry.symbol = buf;
            entry.orphan = true;
        }
        return entry;
    }

    /// One entry per descriptor, in key order.
    std::vector<AemSymbol> all_entries() const
    {
        std::vector<AemSymbol> out;
        out.reserve(descriptors.size());
        for (auto const& [key, raw] : by_key) {
            out.push_back(entry_for(key));
        }
        return out;
    }
};

}  // namespace

std::vector<AemSymbol> derive_aem_symbols(std::span<AemRawDescriptor const> descriptors)
{
    Walker w{descriptors, {}, {}};
    for (auto const& d : descriptors) {
        w.by_key[{d.configuration, d.descriptor_type, d.descriptor_index}] = &d;
    }
    w.claim_all();
    return w.all_entries();
}

}  // namespace statusbar::nanoavb
