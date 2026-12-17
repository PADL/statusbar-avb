#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// DescriptorStorageHandler — a reusable AemEntityHandler backed by a
/// compiled-in (.aem blob) DescriptorStorage.
///
/// This is the canonical "serve everything from a blob" handler. It
/// overrides every on_get_* method to check whether the attached
/// DescriptorStorage has the requested (configuration, type, index)
/// triple and returns true if so. The actual descriptor bytes are
/// already populated into the struct by AemEntityModel's dispatch
/// wrapper (which calls span_load_padded from the same blob), so the
/// handler only needs to approve the response.
///
/// Intended use as a base class
/// ----------------------------
/// Applications that want to override a handful of fields at runtime
/// (e.g. inject the current entity_id, set the current_configuration,
/// patch a dynamic stream_format) should DERIVE from
/// DescriptorStorageHandler and override the handler methods they
/// care about. Each override should first call the base-class method
/// to let the storage preload happen, then patch the desired fields:
///
///     class MyHandler : public DescriptorStorageHandler {
///       public:
///         explicit MyHandler(DescriptorStorage s, Eui64 id)
///             : DescriptorStorageHandler{s}, entity_id_{id} {}
///
///         auto on_get_entity(DescriptorRef ref, uint32_t sym,
///                            DescriptorEntity& desc) -> bool override {
///             if (!DescriptorStorageHandler::on_get_entity(ref, sym, desc))
///                 return false;
///             desc.entity_id = entity_id_;
///             return true;
///         }
///     };
///
/// Standalone use
/// --------------
/// For read-only entities that just need to emit whatever the blob
/// contains (no runtime patching), an instance of DescriptorStorageHandler
/// itself can be passed directly to AemEntityModel / AemCommandHandler
/// without subclassing.

#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_control_types.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avtp/avtp_stream_format.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/nanoavb/nanoavb_aem_entity_handler.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/nanoavb/nanoavb_model_table.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <utility>
#include <vector>

namespace statusbar::nanoavb {

using atdecc::aem::DescriptorStorage;
using atdecc::aem::SignalSource;

/// Handler that serves descriptors out of an attached DescriptorStorage
/// blob. Each on_get_<type> override looks up the (configuration, type,
/// index) triple in the storage and, if found, loads the descriptor's
/// bytes into the caller-supplied struct via span_load_padded. Returns
/// false if the descriptor is not in the blob.
///
/// Self-preload rationale
/// ----------------------
/// AemEntityModel::dispatch_fixed can ALSO preload a descriptor from
/// a DescriptorStorage if one is attached to the model itself — but
/// callers often want to construct an AemEntityModel with just a
/// handler and no separate storage. The handler preloads from its own
/// storage so the behaviour is the same regardless of whether the
/// enclosing AemEntityModel was given a storage. Double-preloading
/// (when both the model and the handler point at the same storage) is
/// a no-op: the second memcpy overwrites the first with identical bytes.
///
/// Intended use as a base class
/// ----------------------------
/// Derive from DescriptorStorageHandler and override the handler
/// methods that need to patch dynamic fields after the storage
/// preload. Each override should first call the base-class method
/// (so the bytes are loaded and the storage presence check runs)
/// and then mutate the fields it owns:
///
///     class MyHandler : public DescriptorStorageHandler {
///       public:
///         explicit MyHandler(DescriptorStorage s, Eui64 id)
///             : DescriptorStorageHandler{s}, entity_id_{id} {}
///
///         auto on_get_entity(DescriptorRef ref, uint32_t sym,
///                            DescriptorEntity& desc) -> bool override {
///             if (!DescriptorStorageHandler::on_get_entity(ref, sym, desc))
///                 return false;
///             desc.entity_id = entity_id_;
///             return true;
///         }
///     };
/// The octets a MATRIX grid of @p cells cells of @p elem octets each takes, or 0 for a grid of more
/// than @p most octets. The count is made in 32 bits and tested before it is made, so it is the
/// same where size_t is 32 bits wide.
[[nodiscard]] constexpr auto matrix_grid_octets(uint32_t const cells, uint32_t const elem, uint32_t const most) noexcept -> uint32_t
{
    bool const fits = can_multiply(cells, elem) && ((cells * elem) <= most);
    return fits ? (cells * elem) : 0;
}

class DescriptorStorageHandler : public AemEntityHandler
{
  public:
    /// Serve the descriptors of @p storage. The run-time tables (selections, current values,
    /// formats, names) get their room now, from @p resource, for what the model declares: each
    /// table is allocated here and nothing is allocated after. A change the model leaves no room
    /// for is refused, as a full table of fixed size refused one.
    explicit DescriptorStorageHandler(
        DescriptorStorage storage, std::pmr::memory_resource* const resource = std::pmr::get_default_resource())
        : selector_states_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR), resource}
        , clock_domain_states_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN), resource}
        , avb_interface_runtime_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_AVB_INTERFACE), resource}
        , control_states_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_CONTROL), resource}
        , control_bytes_{resource}
        , control_knowledge_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_CONTROL), resource}
        , matrix_states_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_MATRIX), resource}
        , matrix_bytes_{resource}
        , mixer_states_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_MIXER), resource}
        , stream_states_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_STREAM_INPUT) + storage.distinct_indexes(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT), resource}
        , sampling_rate_states_{storage.distinct_indexes(atdecc::aem::DESCRIPTOR_AUDIO_UNIT), resource}
        , storage_{storage}
        , object_names_{nameable_descriptors(storage), resource}
    {
        lay_out_control_values();
        lay_out_matrix_values();
    }

    /// Expose the backing blob so the dispatch can resolve descriptor symbols.
    [[nodiscard]] auto descriptor_storage() const noexcept -> DescriptorStorage const* override { return &storage_; }

    /// Its run-time tables, each sized from the model when the handler was made (MemoryMap).
    void map_memory(MemoryMap& map, std::string_view const at) const
    {
        map_value_tables(map, at);
        map_state_tables(map, at);
        map.table(at, "object names", object_names_, MemoryKind::model, "descriptors with an object_name");
    }

    // ---- Top-level ------------------------------------------------------

    auto on_get_entity(DescriptorId id, DescriptorEntity& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        // Reflect the (runtime-changeable) managed entity name, if enabled.
        if (manage_entity_name_) {
            desc.entity_name = entity_name_;
        }
        if (group_name_.has_value()) {
            desc.group_name = *group_name_;
        }
        desc.entity_capabilities.set_flag(added_entity_capabilities_);
        return true;
    }

    /// Set @p bits in the ENTITY descriptor's entity_capabilities on top of
    /// what the blob authors: what the entity is able to do that is decided
    /// when it is built, and not by its model (a profile that answers vendor
    /// unique commands, say). ADP copies the descriptor once, so an entity
    /// already built is told of the change by its owner.
    void add_entity_capabilities(uint32_t const bits) noexcept { added_entity_capabilities_ |= bits; }

    // ---- Built-in entity name (every entity has exactly one) -------------
    //
    // Opt-in: call manage_entity_name(initial), and this handler then serves GET_NAME
    // and SET_NAME for the ENTITY descriptor's entity_name (descriptor_index 0,
    // name_index 0) AND reflects the current value in on_get_entity (so READ_DESCRIPTOR
    // agrees). The name lives in memory -- a controller can change it and read it back,
    // and it resets to the seed on restart. To make it survive a restart, set the change
    // callback and persist there, then seed manage_entity_name() from that store at boot.

    /// Enable built-in entity-name get/set, seeded with @p initial, the
    /// configured name at the first call: a SET_NAME with an empty name goes back to it.
    void manage_entity_name(AtdeccString initial) noexcept
    {
        entity_name_ = initial;
        if (!manage_entity_name_) {
            configured_entity_name_ = initial;  // a later call (a saved name back in force) keeps the configured one
        }
        manage_entity_name_ = true;
    }

    /// The current entity name (meaningful once manage_entity_name() was called).
    [[nodiscard]] auto entity_name() const noexcept -> AtdeccString const& { return entity_name_; }

    /// Called when a controller's SET_NAME requests a new entity name. Return
    /// AEM_STATUS_SUCCESS to accept (the in-memory name then updates; persist to
    /// non-volatile storage here if you want it to survive a restart), or any other
    /// AEM_STATUS_* to reject the change. Unset => accept (in-memory only).
    void set_on_entity_name_changed(statusbar::sg14::inplace_function<uint8_t(AtdeccString const&), 64> fn)
    {
        on_entity_name_changed_ = std::move(fn);
    }

    // ---- Managed per-descriptor object_names (Clause 7.4.17/7.4.18) ------
    //
    // Opt-in like the entity name: call manage_object_names(), and this
    // handler serves GET_NAME and applies SET_NAME (name_index 0) for the
    // renameable widget descriptors — CONTROL, SIGNAL_SELECTOR, MATRIX,
    // CONTROL_BLOCK — with READ_DESCRIPTOR reflecting the override (the
    // on_get_* loads below patch object_name in). Overrides live in RAM
    // and reset to the blob's authored object_name on restart; SET_NAME
    // with an empty name clears back to the authored name.

    void manage_object_names() noexcept { manage_object_names_ = true; }

    /// Told after every name this handler changes but the group_name (the authored one again
    /// when an override is cleared), whoever changed it. An empty function removes it.
    using NameChangedFn =
        statusbar::sg14::inplace_function<void(uint16_t descriptor_type, uint16_t descriptor_index, AtdeccString const& name), 32>;
    void set_on_name_changed(NameChangedFn fn) noexcept { on_name_changed_ = std::move(fn); }

    // ---- User names (Milan v1.3 5.3.13) -----------------------------------
    //
    // Opt-in as well: call manage_user_names(), and this handler serves
    // GET_NAME and applies SET_NAME for the names Milan v1.3 5.3.13 lists
    // beside the entity name: the ENTITY's group_name (name_index 1), and the
    // object_name (name_index 0) of each CONFIGURATION, AUDIO_UNIT,
    // STREAM_INPUT, STREAM_OUTPUT, AVB_INTERFACE, CLOCK_SOURCE, AUDIO_CLUSTER,
    // CLOCK_DOMAIN, CONTROL, TIMING, PTP_INSTANCE and PTP_PORT descriptor.
    // A JACK_INPUT's and a JACK_OUTPUT's as well: 5.3.13 does not list them,
    // and 5.4.2.11 asks for "all the names contained in the descriptors".
    // READ_DESCRIPTOR reflects them. They live in RAM beside the widget
    // names above: set_on_names_changed() tells the owner of each change, so
    // that it can save them ("The PAAD-AE shall save them in a non-volatile
    // memory"), and restore_group_name() and restore_object_name() put saved
    // ones back at a start. SET_NAME with an empty name clears back to the
    // authored name.

    void manage_user_names() noexcept { manage_user_names_ = true; }

    /// One object whose name is not the authored one.
    struct ObjectNameState
    {
        uint16_t descriptor_type{0};
        uint16_t descriptor_index{0};
        AtdeccString name{};
    };

    /// Called after a SET_NAME changed the group name or an object name. A later install
    /// replaces an earlier one. Reactor thread.
    void set_on_names_changed(statusbar::sg14::inplace_function<void(), 64> fn) { on_names_changed_ = std::move(fn); }

    /// Every object name that is not the authored one, in no order.
    [[nodiscard]] auto object_name_overrides() const noexcept -> std::span<ObjectNameState const>
    {
        return {object_names_.data(), object_names_.size()};
    }

    /// The group name a SET_NAME gave; unset while it is the authored one.
    [[nodiscard]] auto group_name_override() const noexcept -> std::optional<AtdeccString> const& { return group_name_; }

    /// A saved group name back in force: no change is told.
    void restore_group_name(AtdeccString const& name) { group_name_ = name; }

    /// A saved object name back in force, no change told. False, and nothing done, for an object
    /// whose name this handler does not manage or the model no longer has.
    auto restore_object_name(uint16_t const descriptor_type, uint16_t const descriptor_index, AtdeccString const& name) -> bool
    {
        DescriptorRef const ref{.configuration_index = 0, .descriptor_type = descriptor_type, .descriptor_index = descriptor_index};
        return manages_object_name_field(ref, 0) && (apply_object_name_override(ref, name) == atdecc::AEM_STATUS_SUCCESS);
    }

    /// The RAM override for (type, index), or nullptr when unset.
    [[nodiscard]] auto object_name_override(uint16_t const descriptor_type, uint16_t const descriptor_index) const noexcept
        -> AtdeccString const*
    {
        for (auto const& s : object_names_) {
            if ((s.descriptor_type == descriptor_type) && (s.descriptor_index == descriptor_index)) {
                return &s.name;
            }
        }
        return nullptr;
    }

    auto on_get_name(DescriptorId id, uint16_t const name_index) const -> std::optional<AtdeccString> override
    {
        if (manages_entity_name_field(id.ref, name_index)) {
            return entity_name_;
        }
        if (manages_group_name_field(id.ref, name_index)) {
            return group_name();
        }
        if (manages_object_name_field(id.ref, name_index)) {
            if (auto const* over = object_name_override(id.ref.descriptor_type, id.ref.descriptor_index)) {
                return *over;
            }
            return authored_object_name(id.ref);
        }
        return std::nullopt;
    }

    auto on_set_name(DescriptorId id, uint16_t const name_index, AtdeccString const& name) -> uint8_t override
    {
        if (manages_entity_name_field(id.ref, name_index)) {
            // An empty name clears a controller's: the configured one again.
            AtdeccString const effective = name.length() == 0 ? configured_entity_name_ : name;
            uint8_t const status = on_entity_name_changed_ ? on_entity_name_changed_(effective) : atdecc::AEM_STATUS_SUCCESS;
            if (status == atdecc::AEM_STATUS_SUCCESS) {
                entity_name_ = effective;
                if (on_name_changed_) {
                    on_name_changed_(id.ref.descriptor_type, id.ref.descriptor_index, entity_name_);
                }
            }
            return status;
        }
        if (manages_group_name_field(id.ref, name_index)) {
            group_name_ = name.length() != 0 ? std::optional{name} : std::nullopt;  // an empty name: the authored one
            return told_names_changed(atdecc::AEM_STATUS_SUCCESS);
        }
        if (manages_object_name_field(id.ref, name_index)) {
            uint8_t const status = told_names_changed(apply_object_name_override(id.ref, name));
            if (status == atdecc::AEM_STATUS_SUCCESS && on_name_changed_) {
                auto const* over = object_name_override(id.ref.descriptor_type, id.ref.descriptor_index);
                on_name_changed_(
                    id.ref.descriptor_type,
                    id.ref.descriptor_index,
                    over != nullptr ? *over : authored_object_name(id.ref).value_or(AtdeccString{}));
            }
            return status;
        }
        return atdecc::AEM_STATUS_NOT_IMPLEMENTED;
    }

    auto on_get_configuration(DescriptorId id, DescriptorConfiguration& desc) -> bool override { return load(id.ref, desc); }

    // ---- Unit descriptors -----------------------------------------------

    auto on_get_audio_unit(DescriptorId id, DescriptorAudioUnit& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        // READ_DESCRIPTOR agrees with GET_SAMPLING_RATE: reflect a runtime
        // sampling-rate selection over the blob's authored current rate.
        if (auto const* state = find_sampling_rate_state(id.ref.descriptor_index)) {
            desc.current_sampling_rate = state->rate;
        }
        return true;
    }

    auto on_get_video_unit(DescriptorId id, DescriptorVideoUnit& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_sensor_unit(DescriptorId id, DescriptorSensorUnit& desc) -> bool override { return load(id.ref, desc); }

    // ---- Streams / Jacks / Interface / Clock ----------------------------

    auto on_get_stream(DescriptorId id, DescriptorStream& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        // READ_DESCRIPTOR agrees with GET_STREAM_FORMAT: reflect a runtime
        // SET_STREAM_FORMAT over the blob's authored current_format.
        if (auto const* state = find_stream_state(id.ref.descriptor_type, id.ref.descriptor_index);
            (state != nullptr) && state->has_format) {
            desc.current_format = state->format;
        }
        return true;
    }

    auto on_get_jack(DescriptorId id, DescriptorJack& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_avb_interface(DescriptorId id, DescriptorAvbInterface& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        // READ_DESCRIPTOR agrees with the NIC and gPTP port the entity really
        // runs on: reflect what the host pushed in over the blob's placeholders.
        if (auto const* rt = find_avb_interface_runtime(id.ref.descriptor_index)) {
            if (rt->identity_valid) {
                // An identity told with no address (the NIC's could not be read) leaves the address as it is.
                desc.mac_address = rt->mac_address == ieee::Eui48{} ? desc.mac_address : rt->mac_address;
                desc.clock_identity = rt->clock_identity;
                desc.port_number = rt->port_number;
            }
            if (rt->gptp_valid) {
                desc.priority1 = rt->priority1;
                desc.clock_class = rt->clock_class;
                desc.offset_scaled_log_variance = rt->offset_scaled_log_variance;
                desc.clock_accuracy = rt->clock_accuracy;
                desc.priority2 = rt->priority2;
                desc.domain_number = rt->domain_number;
                desc.log_sync_interval = static_cast<uint8_t>(rt->log_sync_interval);
                desc.log_announce_interval = static_cast<uint8_t>(rt->log_announce_interval);
                desc.log_pdelay_interval = static_cast<uint8_t>(rt->log_pdelay_interval);
            }
        }
        return true;
    }

    void set_avb_interface_runtime(uint16_t const descriptor_index, AvbInterfaceRuntime const& runtime) override
    {
        for (auto& s : avb_interface_runtime_) {
            if (s.descriptor_index == descriptor_index) {
                s.runtime = runtime;
                return;
            }
        }
        // An interface the model has no AVB_INTERFACE for has no room: nothing would serve it.
        (void)avb_interface_runtime_.try_push_back({.descriptor_index = descriptor_index, .runtime = runtime});
    }

    /// The runtime fields pushed in for AVB_INTERFACE @p descriptor_index, or
    /// nullptr when the blob's authored values still stand.
    [[nodiscard]] auto find_avb_interface_runtime(uint16_t const descriptor_index) const noexcept -> AvbInterfaceRuntime const*
    {
        for (auto const& s : avb_interface_runtime_) {
            if (s.descriptor_index == descriptor_index) {
                return &s.runtime;
            }
        }
        return nullptr;
    }

    auto on_get_clock_source(DescriptorId id, DescriptorClockSource& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_clock_domain(DescriptorId id, DescriptorClockDomain& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        // READ_DESCRIPTOR agrees with GET_CLOCK_SOURCE: reflect a runtime
        // clock-source selection over the blob's authored clock_source_index.
        if (auto const* state = find_clock_domain_state(id.ref.descriptor_index)) {
            desc.clock_source_index = state->clock_source_index;
        }
        return true;
    }

    // ---- Memory / Locale / Strings --------------------------------------

    auto on_get_memory_object(DescriptorId id, DescriptorMemoryObject& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_locale(DescriptorId id, DescriptorLocale& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_strings(DescriptorId id, DescriptorStrings& desc) -> bool override { return load(id.ref, desc); }

    // ---- Ports ----------------------------------------------------------

    auto on_get_stream_port(DescriptorId id, DescriptorStreamPort& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_external_port(DescriptorId id, DescriptorExternalPort& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_internal_port(DescriptorId id, DescriptorInternalPort& desc) -> bool override { return load(id.ref, desc); }

    // ---- Clusters / Maps / Controls -------------------------------------

    auto on_get_audio_cluster(DescriptorId id, DescriptorAudioCluster& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_video_cluster(DescriptorId id, DescriptorVideoCluster& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_sensor_cluster(DescriptorId id, DescriptorSensorCluster& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_audio_map(DescriptorId id, DescriptorAudioMap& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_video_map(DescriptorId id, DescriptorVideoMap& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_sensor_map(DescriptorId id, DescriptorSensorMap& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_control(DescriptorId id, DescriptorControl& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        apply_object_name(id.ref, desc.object_name);  // READ_DESCRIPTOR agrees with SET_NAME
        apply_current_control_values(id.ref, desc);   // ... and with GET_CONTROL
        apply_control_values_known(id.ref, desc);     // ... and says whether the entity knows them
        return true;
    }

    auto on_get_control_block(DescriptorId id, DescriptorControlBlock& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        apply_object_name(id.ref, desc.object_name);
        return true;
    }

    // ---- Signal routing -------------------------------------------------

    auto on_get_signal_selector(DescriptorId id, DescriptorSignalSelector& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        // READ_DESCRIPTOR agrees with GET_SIGNAL_SELECTOR: reflect a runtime
        // selection over the blob's authored current_signal triple.
        if (auto const* state = find_selector_state(id.ref.descriptor_index)) {
            desc.current_signal = state->source;
        }
        apply_object_name(id.ref, desc.object_name);
        return true;
    }

    auto on_get_mixer(DescriptorId id, DescriptorMixer& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_matrix(DescriptorId id, DescriptorMatrix& desc) -> bool override
    {
        if (!load(id.ref, desc)) {
            return false;
        }
        apply_object_name(id.ref, desc.object_name);
        return true;
    }

    auto on_get_matrix_signal(DescriptorId id, DescriptorMatrixSignal& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_signal_splitter(DescriptorId id, DescriptorSignalSplitter& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_signal_combiner(DescriptorId id, DescriptorSignalCombiner& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_signal_demultiplexer(DescriptorId id, DescriptorSignalDemultiplexer& desc) -> bool override
    {
        return load(id.ref, desc);
    }

    auto on_get_signal_multiplexer(DescriptorId id, DescriptorSignalMultiplexer& desc) -> bool override
    {
        return load(id.ref, desc);
    }

    auto on_get_signal_transcoder(DescriptorId id, DescriptorSignalTranscoder& desc) -> bool override { return load(id.ref, desc); }

    // ---- Timing / PTP ---------------------------------------------------

    auto on_get_timing(DescriptorId id, DescriptorTiming& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_ptp_instance(DescriptorId id, DescriptorPtpInstance& desc) -> bool override { return load(id.ref, desc); }

    auto on_get_ptp_port(DescriptorId id, DescriptorPtpPort& desc) -> bool override { return load(id.ref, desc); }

    // ---- Built-in IDENTIFY control (automatic when the blob has one) ------
    //
    // When the blob contains a CONTROL descriptor with the standard IDENTIFY
    // control_type, this handler accepts SET_CONTROL (stores the value) and
    // serves GET_CONTROL for it, so a blob-backed entity honors identify with
    // no per-entity code. The externally visible indicator is the
    // AemCommandHandler's identify_changed callback (fired on the successful
    // SET); the stored value keeps GET_CONTROL and polling controllers honest.

    auto on_set_descriptor_value(uint16_t command_type, DescriptorId id, std::span<uint8_t const> value) -> uint8_t override
    {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        if ((command_type == atdecc::AEM_COMMAND_SET_CONTROL) && (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL)) {
            // Generic CONTROL built-in (kit phase 4): validate, offer to the
            // change callback, store. IDENTIFY additionally mirrors into
            // identify_value_ (the identify_changed indicator + accessor).
            auto const status = set_control(id.ref, value);
            if ((status == atdecc::AEM_STATUS_SUCCESS) && is_identify_control(id.ref) && (!value.empty())) {
                identify_value_ = value[0];
            }
            return status;
        }
        if ((command_type == atdecc::AEM_COMMAND_SET_SIGNAL_SELECTOR) &&
            (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR)) {
            return set_signal_selector(id.ref, value);
        }
        if ((command_type == atdecc::AEM_COMMAND_SET_MATRIX) && (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_MATRIX)) {
            return set_matrix(id.ref, value);
        }
        if ((command_type == atdecc::AEM_COMMAND_SET_MIXER) && (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_MIXER)) {
            return set_mixer(id.ref, value);
        }
        if ((command_type == atdecc::AEM_COMMAND_SET_CLOCK_SOURCE) &&
            (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN)) {
            return set_clock_source(id.ref, value);
        }
        if ((command_type == atdecc::AEM_COMMAND_SET_STREAM_FORMAT) && is_stream_descriptor(id.ref.descriptor_type)) {
            return set_stream_format(id.ref, value);
        }
        if ((command_type == atdecc::AEM_COMMAND_SET_SAMPLING_RATE) &&
            (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_AUDIO_UNIT)) {
            return set_sampling_rate(id.ref, value);
        }
        if (((command_type == atdecc::AEM_COMMAND_START_STREAMING) || (command_type == atdecc::AEM_COMMAND_STOP_STREAMING)) &&
            is_stream_descriptor(id.ref.descriptor_type)) {
            return set_streaming(id.ref, command_type == atdecc::AEM_COMMAND_START_STREAMING);
        }
        return AemEntityHandler::on_set_descriptor_value(command_type, id, value);
    }

    auto on_get_descriptor_value(uint16_t command_type, DescriptorId id, std::span<uint8_t const> request, std::span<uint8_t> out)
        -> size_t override
    {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        if ((command_type == atdecc::AEM_COMMAND_GET_CONTROL) && is_identify_control(id.ref) && (!out.empty())) {
            out[0] = identify_value_;
            return 1;
        }
        if ((command_type == atdecc::AEM_COMMAND_GET_SIGNAL_SELECTOR) &&
            (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR) && (out.size() >= SELECTOR_VALUE_WIRE_SIZE)) {
            if (auto const current = current_selector_source(id.ref)) {
                // The source triple + reserved tail of AemSignalSelectorPayload
                // (the generic framing supplies the descriptor type/index head).
                span_store(out.first(SignalSource::LENGTH), *current);
                span_store(out.subspan(SignalSource::LENGTH, 2), atdecc::doublet_t{0});
                return SELECTOR_VALUE_WIRE_SIZE;
            }
            return 0;  // no such selector in the blob
        }
        if ((command_type == atdecc::AEM_COMMAND_GET_MATRIX) && (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_MATRIX)) {
            return get_matrix(id.ref, request, out);
        }
        if ((command_type == atdecc::AEM_COMMAND_GET_MIXER) && (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_MIXER)) {
            return get_mixer(id.ref, out);
        }
        if ((command_type == atdecc::AEM_COMMAND_GET_CLOCK_SOURCE) &&
            (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN) && (out.size() >= CLOCK_SOURCE_VALUE_WIRE_SIZE)) {
            if (auto const current = current_clock_source(id.ref)) {
                // The clock_source_index + reserved tail of AemClockSourcePayload
                // (the generic framing supplies the descriptor type/index head).
                atdecc::doublet_t const cs{*current};
                atdecc::doublet_t const reserved{0};
                span_store(out.subspan(0, 2), cs);
                span_store(out.subspan(2, 2), reserved);
                return CLOCK_SOURCE_VALUE_WIRE_SIZE;
            }
            return 0;  // no such CLOCK_DOMAIN in the blob
        }
        if ((command_type == atdecc::AEM_COMMAND_GET_CONTROL) && (id.ref.descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL)) {
            return get_control(id.ref, out);  // generic CONTROL built-in (kit phase 4)
        }
        return AemEntityHandler::on_get_descriptor_value(command_type, id, request, out);
    }

    /// The stored identify value (0 = off, non-zero = identifying).
    [[nodiscard]] auto identify_value() const noexcept -> uint8_t { return identify_value_; }

    // ---- Built-in SIGNAL_SELECTOR (automatic when the blob has one) --------
    //
    // SET_SIGNAL_SELECTOR is accepted when the requested source is one of the
    // descriptor's authored sources; the current selection lives in RAM
    // (keyed by descriptor index) and GET_SIGNAL_SELECTOR / READ_DESCRIPTOR
    // reflect it. The change callback is where the application actually
    // reroutes its signal path; returning any status other than SUCCESS
    // rejects the change and keeps the previous selection.

    /// Called when SET_SIGNAL_SELECTOR requests a new source (already
    /// validated against the descriptor's sources list). Return
    /// AEM_STATUS_SUCCESS to accept, any other AEM_STATUS_* to reject.
    /// Unset => accept (in-memory only).
    void set_on_signal_selector_changed(
        statusbar::sg14::inplace_function<uint8_t(uint16_t /*descriptor_index*/, SignalSource const&), 64> fn)
    {
        on_signal_selector_changed_ = std::move(fn);
    }

    /// The selector's current source: the runtime selection when one was
    /// made, otherwise the blob's authored current_signal triple.
    /// nullopt when the blob has no such SIGNAL_SELECTOR descriptor.
    [[nodiscard]] auto current_selector_source(DescriptorRef ref) const noexcept -> std::optional<SignalSource>
    {
        if (auto const* state = find_selector_state(ref.descriptor_index)) {
            return state->source;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorSignalSelector::LENGTH)) {
            return std::nullopt;
        }
        SignalSource current{};
        span_load(current, blob->subspan(CURRENT_SIGNAL_OFFSET, SignalSource::LENGTH));
        return current;
    }

    // ---- Built-in CLOCK_SOURCE selection (automatic; kit phase 3) ----------
    //
    // SET_CLOCK_SOURCE is accepted when the requested clock_source_index is
    // one of the CLOCK_DOMAIN's authored clock_sources; the current selection
    // lives in RAM (keyed by descriptor index) and GET_CLOCK_SOURCE /
    // READ_DESCRIPTOR reflect it. The change callback is where the
    // application actually re-clocks (e.g. swap the media clock's rate source
    // to a CRF recovery); returning any status other than SUCCESS rejects the
    // change and keeps the previous selection.

    /// Called when SET_CLOCK_SOURCE requests a new source (already validated
    /// against the CLOCK_DOMAIN's clock_sources list). Return
    /// AEM_STATUS_SUCCESS to accept, any other AEM_STATUS_* to reject.
    /// Unset => accept (in-memory only).
    void set_on_clock_source_changed(
        statusbar::sg14::inplace_function<uint8_t(uint16_t /*clock_domain_index*/, uint16_t /*clock_source_index*/), 64> fn)
    {
        on_clock_source_changed_ = std::move(fn);
    }

    /// The CLOCK_DOMAIN's current clock source index: the runtime selection
    /// when one was made, otherwise the blob's authored clock_source_index.
    /// nullopt when the blob has no such CLOCK_DOMAIN descriptor.
    [[nodiscard]] auto current_clock_source(DescriptorRef ref) const noexcept -> std::optional<uint16_t>
    {
        if (auto const* state = find_clock_domain_state(ref.descriptor_index)) {
            return state->clock_source_index;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorClockDomain::LENGTH)) {
            return std::nullopt;
        }
        atdecc::doublet_t cs{};
        span_load(cs, blob->subspan(CLOCK_DOMAIN_SOURCE_INDEX_FIELD, 2));
        return cs.get();
    }

    // ---- Built-in generic CONTROL values (automatic; kit phase 4) ----------
    //
    // ANY CONTROL descriptor in the blob gets SET_CONTROL / GET_CONTROL
    // handling out of the box (previously only IDENTIFY): the SET payload
    // (the control's CURRENT values) is size-validated against the
    // descriptor's value type and count, stored in RAM keyed by descriptor
    // index, and served by GET_CONTROL / a controller poll; before any SET,
    // GET falls back to the current values authored in the blob's
    // value_details. The change callback is the veto/apply hook where the
    // application consumes the value (e.g. a gain into its DSP); returning
    // any status other than SUCCESS rejects and keeps the previous value.

    /// Called when SET_CONTROL delivers a new value payload for a
    /// non-IDENTIFY CONTROL (size already validated for linear types).
    /// Return AEM_STATUS_SUCCESS to accept, any other AEM_STATUS_* to
    /// reject. Unset => accept (in-memory only).
    void set_on_control_changed(
        statusbar::sg14::inplace_function<uint8_t(uint16_t /*control_index*/, std::span<uint8_t const> /*value*/), 64> fn)
    {
        on_control_changed_ = std::move(fn);
    }

    // ---- Built-in MATRIX (automatic when the blob has one) -----------------
    //
    // SET_MATRIX applies region writes (rep / direction / value_count /
    // item_offset per Clause 7.4.33) to an in-RAM width x height value grid
    // seeded from the descriptor's authored current value; GET_MATRIX reads
    // regions back. Only linear control_value_types are supported, and the
    // grid must fit MAX_MATRIX_VALUE_BYTES. The change callback receives the
    // full pending MatrixWrite (region + incoming values) before the grid is
    // touched; returning any status other than SUCCESS rejects the write.

    /// A rectangular subregion of a matrix (columns x rows).
    struct MatrixRegion
    {
        uint16_t column{0};
        uint16_t row{0};
        uint16_t width{0};
        uint16_t height{0};
    };

    /// One pending SET_MATRIX region write, handed to the change callback
    /// BEFORE the grid is modified so it can be vetoed. The incoming
    /// values ride along (the grid still holds the old values during the
    /// callback; matrix_cell() reflects the new state only after the SET
    /// completes).
    struct MatrixWrite
    {
        MatrixRegion region{};
        uint16_t direction{0};              ///< Table 7-146: 0 horizontal, 1 vertical
        uint16_t item_offset{0};            ///< cells skipped before applying, in `direction` order
        uint16_t value_count{0};            ///< elements in `values`
        bool rep{false};                    ///< values repeat to fill the region
        uint8_t elem_size{0};               ///< bytes per matrix point value
        std::span<uint8_t const> values{};  ///< value_count * elem_size bytes (valid only during the call)
    };

    /// Called when SET_MATRIX requests a region write (already validated
    /// against the descriptor's dimensions) — this is where the
    /// application applies the incoming crosspoint values to its DSP.
    /// Return AEM_STATUS_SUCCESS to accept, any other AEM_STATUS_* to
    /// reject (the grid is then left untouched).
    void set_on_matrix_changed(statusbar::sg14::inplace_function<uint8_t(uint16_t /*descriptor_index*/, MatrixWrite const&), 64> fn)
    {
        on_matrix_changed_ = std::move(fn);
    }

    /// Read one matrix cell's current value bytes (element size = the
    /// matrix's control_value_type element). Returns the number of bytes
    /// written to @p out (0 if the matrix/cell is unknown or out is small).
    [[nodiscard]] auto matrix_cell(DescriptorRef ref, uint16_t const column, uint16_t const row, std::span<uint8_t> out) noexcept
        -> size_t
    {
        auto* const state = find_or_init_matrix_state(ref);
        if ((state == nullptr) || (column >= state->width) || (row >= state->height) || (out.size() < state->elem_size)) {
            return 0;
        }
        size_t const elem = state->elem_size;
        size_t const off = ((size_t{row} * state->width) + column) * elem;
        span_copy(out.first(elem), matrix_values(*state).subspan(off, elem));
        return elem;
    }

    // ---- Built-in MIXER (automatic when the blob has one) ------------------
    //
    // A MIXER carries ONE control value (of its linear control_value_type)
    // governing the mix of its sources. SET_MIXER validates the incoming
    // value size, offers it to the change callback, and stores it in RAM
    // (seeded from the descriptor's authored `current` field); GET_MIXER
    // serves the stored value back.

    /// Called when SET_MIXER carries a size-valid value for a MIXER the
    /// blob authors — this is where the application applies the new mix
    /// value to its DSP. Return AEM_STATUS_SUCCESS to accept, any other
    /// AEM_STATUS_* to reject (the stored value is then left untouched).
    void set_on_mixer_changed(
        statusbar::sg14::inplace_function<uint8_t(uint16_t /*descriptor_index*/, std::span<uint8_t const> /*value*/), 64> fn)
    {
        on_mixer_changed_ = std::move(fn);
    }

    /// Read the mixer's current value bytes (element size = the mixer's
    /// control_value_type element). Returns the number of bytes written
    /// to @p out (0 if the mixer is unknown or out is small).
    [[nodiscard]] auto mixer_value(DescriptorRef ref, std::span<uint8_t> out) noexcept -> size_t
    {
        auto* const state = find_or_init_mixer_state(ref);
        if ((state == nullptr) || (out.size() < state->elem_size)) {
            return 0;
        }
        span_copy(out.first(state->elem_size), make_const_span(state->value, {.start = 0, .length = state->elem_size}));
        return state->elem_size;
    }

    // ---- Built-in STREAM lifecycle (kit phase 5) ---------------------------
    //
    // SET_STREAM_FORMAT validates the requested format against the STREAM
    // descriptor's authored formats (current_format + the stream_formats
    // trailer, an "up to" entry of which describes a range of channel
    // counts), offers it to a veto/apply callback, and stores it in RAM;
    // GET_STREAM_FORMAT and READ_DESCRIPTOR then serve the runtime value.
    // START/STOP_STREAMING latch a per-stream streaming/stopped state the
    // data plane can honor via the change callback. SET_SAMPLING_RATE does
    // the same for AUDIO_UNIT against its authored sampling_rates.

    /// Called when SET_STREAM_FORMAT carries a supported format — this is
    /// where the application re-configures its serializers. Return
    /// AEM_STATUS_SUCCESS to accept, any other AEM_STATUS_* to reject.
    void set_on_stream_format_changed(statusbar::sg14::inplace_function<
                                      uint8_t(uint16_t /*descriptor_type*/, uint16_t /*descriptor_index*/, uint64_t /*format*/),
                                      64> fn)
    {
        on_stream_format_changed_ = std::move(fn);
    }

    /// The stream's runtime current_format (falls back to the blob's
    /// authored current_format; nullopt if the blob has no such stream).
    [[nodiscard]] auto current_stream_format(DescriptorRef ref) noexcept -> std::optional<ieee::Eui64>
    {
        if (auto const* state = find_stream_state(ref.descriptor_type, ref.descriptor_index);
            (state != nullptr) && state->has_format) {
            return state->format;
        }
        return authored_stream_format(ref);
    }

    /// The stream's authored current_format: the blob's (a SET_STREAM_FORMAT changes the runtime
    /// format only); nullopt if the blob has no such stream.
    [[nodiscard]] auto authored_stream_format(DescriptorRef ref) const noexcept -> std::optional<ieee::Eui64>
    {
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < (STREAM_CURRENT_FORMAT_FIELD + 8))) {
            return std::nullopt;
        }
        ieee::Eui64 authored{};
        span_load(authored, blob->subspan(STREAM_CURRENT_FORMAT_FIELD, 8));
        return authored;
    }

    /// Whether @p format is one the stream's descriptor lists (its authored current_format or its
    /// stream_formats), as SET_STREAM_FORMAT requires (IEEE 1722.1-2021 Clause 7.4.9); false
    /// when the blob has no such stream.
    [[nodiscard]] auto stream_format_listed(DescriptorRef ref, ieee::Eui64 const& format) const noexcept -> bool
    {
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        return blob.has_value() && (blob->size() >= atdecc::aem::DescriptorStream::MINIMUM_LENGTH) &&
            stream_format_supported(*blob, format);
    }

    /// Make listed @p format the stream's runtime current_format without the stream-format
    /// callback, for a change the entity's data plane has already made, or for the format saved
    /// before a restart (Milan v1.3 Sections 5.3.7.1 and 5.3.8.1: "The current format shall be
    /// saved in a non-volatile memory and restored after a power cycle"). No controller is told.
    /// False, with nothing changed, when the descriptor does not list it or the blob has no
    /// such stream.
    [[nodiscard]] auto set_runtime_stream_format(DescriptorRef ref, ieee::Eui64 const& format) noexcept -> bool
    {
        if (!stream_format_listed(ref, format)) {
            return false;
        }
        auto* const state = find_or_init_stream_state(ref);
        if (state == nullptr) {
            return false;
        }
        state->format = format;
        state->has_format = true;
        return true;
    }

    /// Called when START/STOP_STREAMING flips a stream's streaming state —
    /// this is where the application gates its transmitter. Return
    /// AEM_STATUS_SUCCESS to accept, any other AEM_STATUS_* to reject.
    void set_on_streaming_changed(statusbar::sg14::inplace_function<
                                  uint8_t(uint16_t /*descriptor_type*/, uint16_t /*descriptor_index*/, bool /*streaming*/),
                                  64> fn)
    {
        on_streaming_changed_ = std::move(fn);
    }

    /// False only after a STOP_STREAMING on this stream (streams default
    /// to streaming; unknown streams report streaming too).
    [[nodiscard]] auto is_streaming(uint16_t const descriptor_type, uint16_t const descriptor_index) const noexcept -> bool
    {
        auto const* state = find_stream_state(descriptor_type, descriptor_index);
        return (state == nullptr) || (!state->stopped);
    }

    /// Called when SET_SAMPLING_RATE carries an authored rate for an
    /// AUDIO_UNIT — this is where the application re-clocks. Return
    /// AEM_STATUS_SUCCESS to accept, any other AEM_STATUS_* to reject.
    void set_on_sampling_rate_changed(
        statusbar::sg14::inplace_function<uint8_t(uint16_t /*audio_unit_index*/, uint32_t /*rate*/), 64> fn)
    {
        on_sampling_rate_changed_ = std::move(fn);
    }

    /// A sampling rate saved before a restart back in force for AUDIO_UNIT
    /// @p audio_unit of configuration 0, as a SET_SAMPLING_RATE of it would
    /// put it (Milan v1.3 5.3.5.1: "saved in a non-volatile memory and
    /// restored after a power cycle"): checked against the unit's rates,
    /// handed to the hook, and recorded when the hook takes it. No controller
    /// is told. The AEM status; nothing changes unless SUCCESS.
    [[nodiscard]] auto restore_sampling_rate(uint16_t const audio_unit, uint32_t const rate) -> uint8_t
    {
        std::array<uint8_t, 4> value{};
        span_store(std::span{value}, ieee::quadlet_t{rate});
        DescriptorRef const ref{
            .configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_AUDIO_UNIT, .descriptor_index = audio_unit};
        return set_sampling_rate(ref, value);
    }

    /// The audio unit's runtime sampling rate (falls back to the blob's
    /// authored current_sampling_rate; nullopt if no such AUDIO_UNIT).
    [[nodiscard]] auto current_sampling_rate(DescriptorRef ref) noexcept -> std::optional<uint32_t>
    {
        if (auto const* state = find_sampling_rate_state(ref.descriptor_index)) {
            return state->rate;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < (AUDIO_UNIT_CURRENT_RATE_FIELD + 4))) {
            return std::nullopt;
        }
        ieee::quadlet_t rate{0};
        span_load(rate, blob->subspan(AUDIO_UNIT_CURRENT_RATE_FIELD, 4));
        return rate.get();
    }

    // ---- Runtime settings (for an entity that saves them) -------------------
    // What controllers changed from the blob's authored values (Milan v1.2 Section 5.3);
    // restore them through on_set_descriptor_value and on_set_name.

    /// @p fn(descriptor_type, descriptor_index, format) per stream with a
    /// SET_STREAM_FORMAT in force.
    template <typename Fn>
    // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward) - fn is called, not forwarded
    void for_each_runtime_stream_format(Fn&& fn) const
    {
        for (auto const& state : stream_states_) {
            if (state.has_format) {
                fn(state.descriptor_type, state.descriptor_index, state.format);
            }
        }
    }
    /// @p fn(clock_domain_index, clock_source_index) per CLOCK_DOMAIN with a
    /// SET_CLOCK_SOURCE in force.
    template <typename Fn>
    // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward) - fn is called, not forwarded
    void for_each_runtime_clock_source(Fn&& fn) const
    {
        for (auto const& state : clock_domain_states_) {
            fn(state.descriptor_index, state.clock_source_index);
        }
    }
    /// @p fn(audio_unit_index, rate) per AUDIO_UNIT with a SET_SAMPLING_RATE in force.
    template <typename Fn>
    // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward) - fn is called, not forwarded
    void for_each_runtime_sampling_rate(Fn&& fn) const
    {
        for (auto const& state : sampling_rate_states_) {
            fn(state.descriptor_index, state.rate);
        }
    }
    /// @p fn(descriptor_type, descriptor_index, name) per managed object_name
    /// override (manage_object_names).
    template <typename Fn>
    // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward) - fn is called, not forwarded
    void for_each_object_name_override(Fn&& fn) const
    {
        for (auto const& state : object_names_) {
            fn(state.descriptor_type, state.descriptor_index, state.name);
        }
    }

    /// Access the underlying storage (useful for derived handlers that
    /// want to look up additional blobs beyond descriptors).
    [[nodiscard]] auto storage() const noexcept -> DescriptorStorage const& { return storage_; }

  private:
    // ---- Shared wire / state-table helpers --------------------------------

    [[nodiscard]] static auto read_u16(std::span<uint8_t const> const bytes, size_t const off) noexcept -> uint16_t
    {
        atdecc::doublet_t v{};
        span_load(v, bytes.subspan(off, 2));
        return v.get();
    }

    static void write_u16(std::span<uint8_t> const bytes, size_t const off, uint16_t const value) noexcept
    {
        atdecc::doublet_t const v{value};
        span_store(bytes.subspan(off, 2), v);
    }

    /// True when @p wanted appears in the blob's authored list of T
    /// entries; the list's byte offset and entry count are read from the
    /// doublet fields at @p offset_field / @p count_field. Entries that
    /// would run past the blob's end are ignored.
    template <typename T>
    [[nodiscard]] static auto blob_list_contains(
        std::span<uint8_t const> const blob, size_t const offset_field, size_t const count_field, T const& wanted) noexcept -> bool
    {
        return blob_list_any<T>(blob, offset_field, count_field, [&wanted](T const& entry) { return entry == wanted; });
    }

    /// True when @p accepts says so of an entry of the blob's authored list
    /// of T entries, found as blob_list_contains() finds it.
    template <typename T, typename Accepts>
    [[nodiscard]] static auto blob_list_any(
        std::span<uint8_t const> const blob, size_t const offset_field, size_t const count_field, Accepts const& accepts) noexcept
        -> bool
    {
        size_t const offset = read_u16(blob, offset_field);
        size_t const count = read_u16(blob, count_field);
        for (size_t i = 0; i < count; ++i) {
            size_t const off = offset + (i * sizeof(T));
            if ((off + sizeof(T)) > blob.size()) {
                break;
            }
            T candidate{};
            span_load(candidate, blob.subspan(off, sizeof(T)));
            if (accepts(candidate)) {
                return true;
            }
        }
        return false;
    }

    /// The first entry in the runtime state table matching @p pred, or
    /// nullptr.
    template <typename Table, typename Pred>
    [[nodiscard]] static auto find_state(Table& states, Pred const pred) noexcept -> decltype(states.data())
    {
        for (auto& s : states) {
            if (pred(s)) {
                return &s;
            }
        }
        return nullptr;
    }

    /// The entry matching @p pred, appending @p fresh when absent.
    /// nullptr when the table is full.
    template <typename Table, typename Pred>
    [[nodiscard]] static auto find_or_push_state(Table& states, Pred const pred, typename Table::value_type const& fresh) noexcept
        -> decltype(states.data())
    {
        if (auto* const s = find_state(states, pred)) {
            return s;
        }
        return states.try_push_back(fresh);
    }

    /// Predicate matching a runtime state entry by its descriptor_index.
    [[nodiscard]] static constexpr auto by_index(uint16_t const descriptor_index) noexcept
    {
        return [descriptor_index](auto const& s) noexcept { return s.descriptor_index == descriptor_index; };
    }

    /// Predicate matching a runtime state entry by descriptor type + index
    /// (streams come in INPUT and OUTPUT flavours sharing one table).
    [[nodiscard]] static constexpr auto by_stream(uint16_t const descriptor_type, uint16_t const descriptor_index) noexcept
    {
        return [descriptor_type, descriptor_index](auto const& s) noexcept {
            return (s.descriptor_type == descriptor_type) && (s.descriptor_index == descriptor_index);
        };
    }

    /// True if @p ref names a CONTROL descriptor whose control_type EUI-64
    /// is the standard IDENTIFY type.
    [[nodiscard]] auto is_identify_control(DescriptorRef ref) const noexcept -> bool
    {
        if (ref.descriptor_type != atdecc::aem::DESCRIPTOR_CONTROL) {
            return false;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorControl::LENGTH)) {
            return false;
        }
        ieee::Eui64 control_type{};
        span_load(control_type, blob->subspan(CONTROL_TYPE_FIELD, sizeof(ieee::Eui64)));
        return control_type == atdecc::aem::CONTROL_TYPE_IDENTIFY;
    }

    uint8_t identify_value_{0};

    // SIGNAL_SELECTOR wire geometry, derived from the shared wire structs.
    static constexpr size_t SELECTOR_VALUE_WIRE_SIZE = atdecc::aem::AemSignalSelectorPayload::LENGTH -
        offsetof(atdecc::aem::AemSignalSelectorPayload, source);  // triple + reserved doublet
    static constexpr size_t SOURCES_OFFSET_FIELD = offsetof(atdecc::aem::DescriptorSignalSelector, sources_offset);
    static constexpr size_t NUMBER_OF_SOURCES_FIELD = offsetof(atdecc::aem::DescriptorSignalSelector, number_of_sources);
    static constexpr size_t CURRENT_SIGNAL_OFFSET = offsetof(atdecc::aem::DescriptorSignalSelector, current_signal);

    /// A runtime signal-selector selection (descriptor index -> source).
    struct SelectorState
    {
        uint16_t descriptor_index{0};
        SignalSource source{};
    };

    [[nodiscard]] auto find_selector_state(uint16_t const descriptor_index) const noexcept -> SelectorState const*
    {
        return find_state(selector_states_, by_index(descriptor_index));
    }

    /// Apply a SET_SIGNAL_SELECTOR value ({signal_type, signal_index,
    /// signal_output}) to the selector at @p ref.
    [[nodiscard]] auto set_signal_selector(DescriptorRef ref, std::span<uint8_t const> value) -> uint8_t
    {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        if (value.size() < SignalSource::LENGTH) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorSignalSelector::LENGTH)) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        SignalSource requested{};
        span_load(requested, value.first(SignalSource::LENGTH));

        // The requested source must be one of the descriptor's authored sources.
        if (!blob_list_contains(*blob, SOURCES_OFFSET_FIELD, NUMBER_OF_SOURCES_FIELD, requested)) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }

        if (on_signal_selector_changed_) {
            if (auto const status = on_signal_selector_changed_(ref.descriptor_index, requested);
                status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
        }

        auto* const state = find_or_push_state(
            selector_states_, by_index(ref.descriptor_index), SelectorState{.descriptor_index = ref.descriptor_index});
        if (state == nullptr) {
            return atdecc::AEM_STATUS_NO_RESOURCES;
        }
        state->source = requested;
        return atdecc::AEM_STATUS_SUCCESS;
    }

    ModelTable<SelectorState> selector_states_;
    statusbar::sg14::inplace_function<uint8_t(uint16_t, SignalSource const&), 64> on_signal_selector_changed_{};

    // CLOCK_SOURCE built-in machinery. DescriptorClockDomain wire offsets and
    // the SET/GET_CLOCK_SOURCE value shape (clock_source_index + reserved,
    // after the 4-byte descriptor header).
    static constexpr size_t CLOCK_DOMAIN_SOURCE_INDEX_FIELD = offsetof(atdecc::aem::DescriptorClockDomain, clock_source_index);
    static constexpr size_t CLOCK_DOMAIN_SOURCES_OFFSET_FIELD = offsetof(atdecc::aem::DescriptorClockDomain, clock_sources_offset);
    static constexpr size_t CLOCK_DOMAIN_SOURCES_COUNT_FIELD = offsetof(atdecc::aem::DescriptorClockDomain, clock_sources_count);
    static constexpr size_t CLOCK_SOURCE_VALUE_WIRE_SIZE =
        atdecc::aem::AemClockSourcePayload::LENGTH - offsetof(atdecc::aem::AemClockSourcePayload, clock_source_index);

    /// The runtime clock-source selection for one CLOCK_DOMAIN descriptor.
    struct ClockDomainState
    {
        uint16_t descriptor_index{0};
        uint16_t clock_source_index{0};
    };

    [[nodiscard]] auto find_clock_domain_state(uint16_t const descriptor_index) const noexcept -> ClockDomainState const*
    {
        return find_state(clock_domain_states_, by_index(descriptor_index));
    }

    /// Apply a SET_CLOCK_SOURCE value (clock_source_index doublet) to the
    /// CLOCK_DOMAIN at @p ref.
    [[nodiscard]] auto set_clock_source(DescriptorRef ref, std::span<uint8_t const> value) -> uint8_t
    {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        if (value.size() < 2) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorClockDomain::LENGTH)) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        atdecc::doublet_t requested{};
        span_load(requested, value.subspan(0, 2));

        // The requested index must be one of the domain's authored clock sources.
        if (!blob_list_contains(*blob, CLOCK_DOMAIN_SOURCES_OFFSET_FIELD, CLOCK_DOMAIN_SOURCES_COUNT_FIELD, requested)) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }

        // No room to keep the selection: refused before the application re-clocks.
        if (find_clock_domain_state(ref.descriptor_index) == nullptr &&
            clock_domain_states_.size() == clock_domain_states_.capacity()) {
            return atdecc::AEM_STATUS_NO_RESOURCES;
        }
        if (on_clock_source_changed_) {
            if (auto const status = on_clock_source_changed_(ref.descriptor_index, requested.get());
                status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
        }

        auto* const state = find_or_push_state(
            clock_domain_states_, by_index(ref.descriptor_index), ClockDomainState{.descriptor_index = ref.descriptor_index});
        if (state == nullptr) {
            return atdecc::AEM_STATUS_NO_RESOURCES;
        }
        state->clock_source_index = requested.get();
        return atdecc::AEM_STATUS_SUCCESS;
    }

  public:
    /// The clock source a saved state names for the CLOCK_DOMAIN at @p ref,
    /// put in force as an accepted SET_CLOCK_SOURCE leaves it, with nobody
    /// asked and nobody notified (on_clock_source_changed is not called).
    /// False, and nothing changed, for a domain the model lacks or a source
    /// that is not one of the domain's list.
    [[nodiscard]] auto set_runtime_clock_source(DescriptorRef ref, uint16_t const clock_source_index) -> bool
    {
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        atdecc::doublet_t const requested{clock_source_index};
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorClockDomain::LENGTH) ||
            (!blob_list_contains(*blob, CLOCK_DOMAIN_SOURCES_OFFSET_FIELD, CLOCK_DOMAIN_SOURCES_COUNT_FIELD, requested))) {
            return false;
        }
        auto* const state = find_or_push_state(
            clock_domain_states_, by_index(ref.descriptor_index), ClockDomainState{.descriptor_index = ref.descriptor_index});
        if (state != nullptr) {
            state->clock_source_index = clock_source_index;
        }
        return state != nullptr;
    }

    /// The current values a SET_CONTROL gave CONTROL @p descriptor_index of configuration 0, as it
    /// carried them. Empty for a control nobody has set: that one has the values its model authors.
    [[nodiscard]] auto set_control_values(uint16_t const descriptor_index) const noexcept -> std::span<uint8_t const>
    {
        auto const* const state = find_control_state(descriptor_index);
        return state != nullptr ? held_values(*state) : std::span<uint8_t const>{};
    }

    /// The values saved before a restart back as the current values of CONTROL @p descriptor_index of
    /// configuration 0, as a SET_CONTROL of them would put them: checked against what the model's
    /// control takes, handed to the control hook, and kept when the hook takes them. No controller is
    /// told. The AEM status; nothing changes unless SUCCESS.
    [[nodiscard]] auto restore_control_values(uint16_t const descriptor_index, std::span<uint8_t const> const value) -> uint8_t
    {
        DescriptorRef const ref{
            .configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = descriptor_index};
        return set_control(ref, value);
    }

    /// What became of a value the entity measured (set_measured_control_values).
    enum class Measured : uint8_t
    {
        unchanged,  ///< the control had that value already
        changed,    ///< it is the control's current value now
        refused,    ///< no such read-only control, or not a value of its size
    };

    /// What the entity itself measured as the current values of CONTROL @p descriptor_index of
    /// configuration 0: a temperature, a load, a level. The control is a read-only one, which no
    /// controller's SET_CONTROL changes; one a controller may set takes its values as a SET_CONTROL does. The
    /// value is checked for its size alone and not against the control's minimum and maximum: a
    /// reading beyond them is what IEEE 1722.1-2021 7.3.5.13 has a controller take for a sign of
    /// trouble, so it is shown and not refused. The control hook is not asked, and nobody is told
    /// here: whoever measured tells the controllers when the answer is changed.
    [[nodiscard]] auto set_measured_control_values(uint16_t const descriptor_index, std::span<uint8_t const> const value)
        -> Measured
    {
        DescriptorRef const ref{
            .configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = descriptor_index};
        if (!takes_measured_values(ref, value)) {
            return Measured::refused;
        }
        std::array<uint8_t, MAX_CONTROL_VALUE_BYTES> current{};
        size_t const held = get_control(ref, current);
        if (std::ranges::equal(std::span<uint8_t const>{current}.first(held), value)) {
            return Measured::unchanged;
        }
        return store_control_value(descriptor_index, value) == atdecc::AEM_STATUS_SUCCESS ? Measured::changed : Measured::refused;
    }

    /// The value type of CONTROL @p descriptor_index of configuration 0, without its r and u bits
    /// (one of atdecc::aem::CONTROL_LINEAR_* and the rest); nullopt for no such control.
    [[nodiscard]] auto control_value_type(uint16_t const descriptor_index) const -> std::optional<uint16_t>
    {
        auto const blob = storage_.get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, descriptor_index);
        bool const whole = blob.has_value() && (blob->size() >= atdecc::aem::DescriptorControl::LENGTH);
        return whole ? std::optional<uint16_t>{control_base_type(*blob)} : std::nullopt;
    }

    /// The current values of CONTROL @p descriptor_index of configuration 0, one after another as a
    /// GET_CONTROL carries them: what was last set or measured, or else what its model authors. For an
    /// entity that measures some of a control's values and leaves the others as they are (an array
    /// with a sensor missing). The octets written; 0 for no such control, a value type with no run
    /// of values, or more than @p out holds.
    [[nodiscard]] auto current_control_values(uint16_t const descriptor_index, std::span<uint8_t> const out) const -> size_t
    {
        DescriptorRef const ref{
            .configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = descriptor_index};
        return get_control(ref, out);
    }

    /// The units of value @p item of CONTROL @p descriptor_index of configuration 0: the unit code, and
    /// the power of ten its numbers on the wire are multiplied by (IEEE 1722.1-2021 7.3.3). For an
    /// entity that writes a measurement into a control in the control's own scale. nullopt for no
    /// such control, and for one whose value type has no units field or whose descriptor ends before it.
    [[nodiscard]] auto control_value_units(uint16_t const descriptor_index, size_t const item) const
        -> std::optional<atdecc::aem::ControlUnits>
    {
        auto const blob = storage_.get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorControl::LENGTH)) {
            return std::nullopt;
        }
        size_t const values_offset = control_field(*blob, CONTROL_VALUES_OFFSET_FIELD);
        return atdecc::aem::control_value_units(
            control_base_type(*blob), blob->subspan(std::min(values_offset, blob->size())), item);
    }

    /// Whether the entity knows the values of CONTROL @p descriptor_index of configuration 0, from
    /// now on. While @p unknown, READ_DESCRIPTOR serves the control with the u bit of its
    /// control_value_type set: "Control value stated in this descriptor is not known or does not yet
    /// exist" (IEEE 1722.1-2021 7.3.6.1). Once it is not, the bit is served clear, whatever the model
    /// authors. A control the entity has said nothing of is served as its model has it. For an
    /// entity that measures a control and could not read one of its values: the value stays as it
    /// was, and the bit is what says not to trust it.
    ///
    /// It is run-time state: the model, and the entity model ID made from it, are what they were.
    /// GET_CONTROL carries values alone, so a controller learns of the bit from the descriptor, and
    /// no notification tells of its change. Whether the call changed what is served; false too for a
    /// new one when the table has no room left: it has room for each CONTROL the model declares.
    auto set_control_values_unknown(uint16_t const descriptor_index, bool const unknown) -> bool
    {
        auto* const said = find_state(control_knowledge_, by_index(descriptor_index));
        if (said != nullptr) {
            return std::exchange(said->unknown, unknown) != unknown;
        }
        return control_knowledge_.try_push_back(ControlKnowledge{.descriptor_index = descriptor_index, .unknown = unknown}) !=
            nullptr;
    }

  private:
    ModelTable<ClockDomainState> clock_domain_states_;

    // ---- AVB_INTERFACE runtime fields (see set_avb_interface_runtime) ------
    struct AvbInterfaceRuntimeState
    {
        uint16_t descriptor_index{0};
        AvbInterfaceRuntime runtime{};
    };
    ModelTable<AvbInterfaceRuntimeState> avb_interface_runtime_;
    statusbar::sg14::inplace_function<uint8_t(uint16_t, uint16_t), 64> on_clock_source_changed_{};

    // Generic CONTROL built-in machinery. DescriptorControl wire offsets
    // (same layout is_identify_control() reads) and the RAM value store.
    static constexpr size_t CONTROL_VALUE_TYPE_FIELD = offsetof(atdecc::aem::DescriptorControl, control_value_type);
    static constexpr size_t CONTROL_TYPE_FIELD = offsetof(atdecc::aem::DescriptorControl, control_type);
    static constexpr size_t CONTROL_VALUES_OFFSET_FIELD = offsetof(atdecc::aem::DescriptorControl, values_offset);
    static constexpr size_t CONTROL_NUMBER_OF_VALUES_FIELD = offsetof(atdecc::aem::DescriptorControl, number_of_values);
    // The most octets one control's current values take: a control whose value type does not fix
    // the size (a string, a vendor's own) gets this much room, and no control gets more. The
    // widest ARRAY control a proxy has carries 32 floats, 128 octets.
    static constexpr size_t MAX_CONTROL_VALUE_BYTES = 160;

    /// The current values one CONTROL descriptor holds in RAM: room for them in control_bytes_, laid
    /// out for the control when the handler was made (lay_out_control_values).
    struct ControlState
    {
        uint16_t descriptor_index{0};
        uint32_t offset{0};  ///< where its room begins in control_bytes_
        uint16_t room{0};    ///< the octets its values can take
        uint16_t length{0};  ///< the octets it holds
        bool held{false};    ///< whether a SET or a measurement gave it values
    };

    /// The state of CONTROL @p descriptor_index while a SET or a measurement gave it values; nullptr
    /// while it has the values its model authors.
    [[nodiscard]] auto find_control_state(uint16_t const descriptor_index) const noexcept -> ControlState const*
    {
        auto const* const state = find_state(control_states_, by_index(descriptor_index));
        return (state != nullptr) && state->held ? state : nullptr;
    }

    /// The values @p state holds.
    [[nodiscard]] auto held_values(ControlState const& state) const noexcept -> std::span<uint8_t const>
    {
        return std::span<uint8_t const>{control_bytes_}.subspan(state.offset, state.length);
    }

    /// The room the values of the CONTROL descriptor @p desc can take: the size its value type and
    /// number_of_values give, else MAX_CONTROL_VALUE_BYTES, and never more than that.
    [[nodiscard]] static auto control_value_room(std::span<uint8_t const> const desc) noexcept -> uint16_t
    {
        if (desc.size() < atdecc::aem::DescriptorControl::LENGTH) {
            return 0;
        }
        auto const room = std::min(expected_control_value_size(desc).value_or(MAX_CONTROL_VALUE_BYTES), MAX_CONTROL_VALUE_BYTES);
        return static_cast<uint16_t>(room);
    }

    /// A state for each CONTROL the model declares, with the room its values need (the most of any
    /// configuration that has the index), then the octets they all take, allocated once.
    void lay_out_control_values()
    {
        storage_.for_each_descriptor(
            atdecc::aem::DESCRIPTOR_CONTROL,
            [this](uint16_t /*configuration*/, uint16_t const index, std::span<uint8_t const> const desc) {
                auto* const state = find_or_push_state(control_states_, by_index(index), ControlState{.descriptor_index = index});
                if (state != nullptr) {
                    state->room = std::max(state->room, control_value_room(desc));
                }
            });
        size_t total = 0;
        for (auto& state : control_states_) {
            state.offset = static_cast<uint32_t>(total);
            total += state.room;
        }
        control_bytes_.resize(total);
    }

    /// What the entity has said of whether it knows a CONTROL's values (set_control_values_unknown).
    struct ControlKnowledge
    {
        uint16_t descriptor_index{0};
        bool unknown{false};
    };

    /// The u bit of @p desc's control_value_type as the entity has said it is for the control
    /// (set_control_values_unknown); left as the model has it for one it has said nothing of.
    void apply_control_values_known(DescriptorRef const ref, atdecc::aem::DescriptorControl& desc) const noexcept
    {
        auto const* const said = find_state(control_knowledge_, by_index(ref.descriptor_index));
        if (said == nullptr) {
            return;
        }
        auto const without = static_cast<uint16_t>(desc.control_value_type.get() & ~atdecc::aem::CONTROL_VALUE_TYPE_UNKNOWN_FLAG);
        desc.control_value_type =
            static_cast<uint16_t>(without | (said->unknown ? atdecc::aem::CONTROL_VALUE_TYPE_UNKNOWN_FLAG : uint16_t{0}));
    }

    /// Where a control's current values sit in its value_details: the size of one, the first one's
    /// offset from the start of value_details, and the distance from one to the next. A linear
    /// control keeps one in each of its entries; an array control keeps them together, after the
    /// fields its items share (IEEE 1722.1-2021 7.3.6.2.1, 7.3.6.2.3).
    struct CurrentLayout
    {
        size_t elem{0};
        size_t first{0};
        size_t stride{0};
    };

    /// The layout of value type @p base; nullopt for a type whose current values are not a run of
    /// numbers of one size (a selector, a string, a vendor's own).
    [[nodiscard]] static auto current_layout(uint16_t const base) noexcept -> std::optional<CurrentLayout>
    {
        bool const linear = atdecc::aem::is_linear_value_type(base);
        if ((!linear) && (!atdecc::aem::is_array_value_type(base))) {
            return std::nullopt;
        }
        size_t const elem = atdecc::aem::control_value_element_size(base);
        return linear
            ? CurrentLayout{.elem = elem, .first = atdecc::aem::linear_entry_current_offset(elem), .stride = atdecc::aem::linear_entry_size(elem)}
            : CurrentLayout{.elem = elem, .first = atdecc::aem::array_current_offset(elem), .stride = elem};
    }

    /// The value type of the CONTROL descriptor @p blob, without its r and u bits.
    [[nodiscard]] static auto control_base_type(std::span<uint8_t const> blob) noexcept -> uint16_t
    {
        return static_cast<uint16_t>(control_field(blob, CONTROL_VALUE_TYPE_FIELD) & atdecc::aem::CONTROL_VALUE_TYPE_MASK);
    }

    /// The expected SET/GET_CONTROL value payload size for the CONTROL at
    /// @p blob: number_of_values x element size for linear and array types;
    /// nullopt for the others (accepted un-validated up to the store's
    /// capacity).
    [[nodiscard]] static auto expected_control_value_size(std::span<uint8_t const> blob) noexcept -> std::optional<size_t>
    {
        auto const layout = current_layout(control_base_type(blob));
        size_t const n = control_field(blob, CONTROL_NUMBER_OF_VALUES_FIELD);
        return layout.has_value() ? std::optional<size_t>{n * layout->elem} : std::nullopt;
    }

    /// Whether each of @p value's elements is one the linear CONTROL at @p blob takes: within its
    /// entry's minimum and maximum and on its step (atdecc::aem::linear_value_allowed; Milan v1.3 5.3.12's
    /// IDENTIFY control takes 0 and 255 alone). A control of another value type, or whose descriptor
    /// names no value details (a values_offset inside its fixed part) or ends before them, is not checked. @p value is of expected_control_value_size().
    [[nodiscard]] static auto control_values_allowed(std::span<uint8_t const> blob, std::span<uint8_t const> value) noexcept -> bool
    {
        auto const base =
            static_cast<uint16_t>(control_field(blob, CONTROL_VALUE_TYPE_FIELD) & atdecc::aem::CONTROL_VALUE_TYPE_MASK);
        size_t const values_offset = control_field(blob, CONTROL_VALUES_OFFSET_FIELD);
        bool const detailed = atdecc::aem::is_linear_value_type(base) && (values_offset >= atdecc::aem::DescriptorControl::LENGTH);
        size_t const elem = detailed ? atdecc::aem::control_value_element_size(base) : 0;
        return (elem == 0) || linear_values_allowed(base, elem, blob.subspan(std::min(values_offset, blob.size())), value);
    }

    /// The doublet at @p field of the CONTROL descriptor @p blob.
    [[nodiscard]] static auto control_field(std::span<uint8_t const> blob, size_t const field) noexcept -> uint16_t
    {
        atdecc::doublet_t v{};
        span_load(v, blob.subspan(field, 2));
        return v.get();
    }

    /// control_values_allowed() over the entries @p details of a linear control of type @p base.
    [[nodiscard]] static auto linear_values_allowed(
        uint16_t const base,
        size_t const elem,
        std::span<uint8_t const> const details,
        std::span<uint8_t const> const value) noexcept -> bool
    {
        size_t const item = atdecc::aem::linear_entry_size(elem);
        for (size_t i = 0; (((i + 1) * elem) <= value.size()) && (((i + 1) * item) <= details.size()); ++i) {
            if (!atdecc::aem::linear_value_allowed(base, elem, details.subspan(i * item, item), value.subspan(i * elem, elem))) {
                return false;
            }
        }
        return true;
    }

    /// Apply a SET_CONTROL current-values payload to the CONTROL at @p ref.
    [[nodiscard]] auto set_control(DescriptorRef ref, std::span<uint8_t const> value) -> uint8_t
    {
        if (auto const refused = control_value_refusal(ref, value); refused != atdecc::AEM_STATUS_SUCCESS) {
            return refused;
        }
        if (on_control_changed_) {
            if (auto const status = on_control_changed_(ref.descriptor_index, value); status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
        }
        return store_control_value(ref.descriptor_index, value);
    }

    /// Whether the CONTROL descriptor @p blob is read only: the r bit of its control_value_type (IEEE
    /// 1722.1-2021 7.3.5.1.1, "Control value may not be changed by an ATDECC Controller").
    [[nodiscard]] static auto is_read_only_control(std::span<uint8_t const> blob) noexcept -> bool
    {
        return (control_field(blob, CONTROL_VALUE_TYPE_FIELD) & atdecc::aem::CONTROL_VALUE_TYPE_READONLY_FLAG) != 0;
    }

    /// Whether @p value can be a measured value of the CONTROL at @p ref: the control is there and read
    /// only, and the value is of its size and fits the store.
    [[nodiscard]] auto takes_measured_values(DescriptorRef ref, std::span<uint8_t const> value) const -> bool
    {
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorControl::LENGTH) || (!is_read_only_control(*blob))) {
            return false;
        }
        auto const expected = expected_control_value_size(*blob);
        return (value.size() <= MAX_CONTROL_VALUE_BYTES) && ((!expected.has_value()) || (value.size() == *expected));
    }

    /// Why @p value cannot be the current values of the CONTROL at @p ref (SUCCESS when it can): no
    /// such control, the wrong size, more than the store holds, or a value outside the control's range
    /// or off its step. A read-only control is not refused here: this is how an entity puts a value in
    /// one of its own (a proxy that mirrors a device's meters does), and a controller's SET_CONTROL of
    /// one is refused before it comes this far (AemCommandHandler).
    [[nodiscard]] auto control_value_refusal(DescriptorRef ref, std::span<uint8_t const> value) const -> uint8_t
    {
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorControl::LENGTH)) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        if (auto const expected = expected_control_value_size(*blob); expected.has_value() && (value.size() != *expected)) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
        if (value.size() > MAX_CONTROL_VALUE_BYTES) {
            return atdecc::AEM_STATUS_NO_RESOURCES;
        }
        return control_values_allowed(*blob, value) ? atdecc::AEM_STATUS_SUCCESS : atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }

    /// Keep @p value as the current values of CONTROL @p descriptor_index.
    [[nodiscard]] auto store_control_value(uint16_t const descriptor_index, std::span<uint8_t const> value) -> uint8_t
    {
        auto* const state = find_state(control_states_, by_index(descriptor_index));
        if ((state == nullptr) || (value.size() > state->room)) {
            return atdecc::AEM_STATUS_NO_RESOURCES;
        }
        std::ranges::copy(value, control_bytes_.begin() + state->offset);
        state->length = static_cast<uint16_t>(value.size());
        state->held = true;
        return atdecc::AEM_STATUS_SUCCESS;
    }

    /// Serve GET_CONTROL for the CONTROL at @p ref: the stored value when a
    /// SET happened or the entity measured one, otherwise the current values
    /// the blob's value_details authors (linear and array types). Returns
    /// bytes written (0 => not implemented for this control).
    [[nodiscard]] auto get_control(DescriptorRef ref, std::span<uint8_t> out) const -> size_t
    {
        if (auto const* state = find_control_state(ref.descriptor_index)) {
            return copy_whole(held_values(*state), out);
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        bool const whole = blob.has_value() && (blob->size() >= atdecc::aem::DescriptorControl::LENGTH);
        return whole ? authored_current_values(*blob, out) : 0;
    }

    /// @p from into @p out when all of it fits; the octets written, 0 when it does not.
    [[nodiscard]] static auto copy_whole(std::span<uint8_t const> const from, std::span<uint8_t> const out) noexcept -> size_t
    {
        if (out.size() < from.size()) {
            return 0;
        }
        std::ranges::copy(from, out.begin());
        return from.size();
    }

    /// The current values the CONTROL descriptor @p blob authors, one after another in @p out as a
    /// GET_CONTROL carries them. 0 for a value type with no such run of values (current_layout), for
    /// more than @p out holds, and for a descriptor that ends before its last value.
    [[nodiscard]] static auto authored_current_values(std::span<uint8_t const> const blob, std::span<uint8_t> const out) noexcept
        -> size_t
    {
        auto const layout = current_layout(control_base_type(blob));
        size_t const n = control_field(blob, CONTROL_NUMBER_OF_VALUES_FIELD);
        size_t const first = control_field(blob, CONTROL_VALUES_OFFSET_FIELD) + (layout.has_value() ? layout->first : 0);
        if ((!layout.has_value()) || (n == 0) || (out.size() < (n * layout->elem)) ||
            ((first + ((n - 1) * layout->stride) + layout->elem) > blob.size())) {
            return 0;
        }
        for (size_t i = 0; i < n; ++i) {
            std::ranges::copy(blob.subspan(first + (i * layout->stride), layout->elem), out.subspan(i * layout->elem).begin());
        }
        return n * layout->elem;
    }

    /// READ_DESCRIPTOR agrees with GET_CONTROL: a value a SET_CONTROL stored,
    /// or the entity measured, replaces the current values in the loaded
    /// descriptor's value_details, for the linear and array types, the same
    /// scope GET_CONTROL's fallback reads. Other types, and a stored value
    /// of another size than the descriptor says, leave the authored trailer
    /// as it is.
    void apply_current_control_values(DescriptorRef const ref, atdecc::aem::DescriptorControl& desc) const noexcept
    {
        auto const* state = find_control_state(ref.descriptor_index);
        auto const layout =
            current_layout(static_cast<uint16_t>(desc.control_value_type.get() & atdecc::aem::CONTROL_VALUE_TYPE_MASK));
        if ((state == nullptr) || (!layout.has_value())) {
            return;
        }
        if (state->length == (size_t{desc.number_of_values.get()} * layout->elem)) {
            overlay_current(desc, held_values(*state), *layout);
        }
    }

    /// Write @p current, one element after another, over the current values
    /// in @p desc's value_details, where @p layout says they sit.
    static void overlay_current(
        atdecc::aem::DescriptorControl& desc, std::span<uint8_t const> current, CurrentLayout const& layout) noexcept
    {
        auto trailer = desc.value_details_bytes_mutable();
        // The value details begin at values_offset in the wire descriptor, so
        // at values_offset - LENGTH in the trailer that follows the fixed fields.
        size_t const first = std::max<size_t>(desc.values_offset.get(), atdecc::aem::DescriptorControl::LENGTH) -
            atdecc::aem::DescriptorControl::LENGTH + layout.first;
        for (size_t i = 0; (i * layout.elem) < current.size(); ++i) {
            size_t const at = first + (i * layout.stride);
            if ((at + layout.elem) > trailer.size()) {
                return;
            }
            std::ranges::copy(current.subspan(i * layout.elem, layout.elem), trailer.subspan(at).begin());
        }
    }

    ModelTable<ControlState> control_states_;
    std::pmr::vector<uint8_t> control_bytes_;  ///< every control's room for its values, laid out once
    ModelTable<ControlKnowledge> control_knowledge_;
    statusbar::sg14::inplace_function<uint8_t(uint16_t, std::span<uint8_t const>), 64> on_control_changed_{};

    // MATRIX built-in machinery. DescriptorMatrix wire offsets and the
    // SET/GET_MATRIX region header (after the 4-byte descriptor header).
    static constexpr size_t MATRIX_CONTROL_VALUE_TYPE_FIELD = offsetof(atdecc::aem::DescriptorMatrix, control_value_type);
    static constexpr size_t MATRIX_WIDTH_FIELD = offsetof(atdecc::aem::DescriptorMatrix, width);
    static constexpr size_t MATRIX_HEIGHT_FIELD = offsetof(atdecc::aem::DescriptorMatrix, height);
    static constexpr size_t MATRIX_VALUES_OFFSET_FIELD = offsetof(atdecc::aem::DescriptorMatrix, values_offset);
    // Region-header field offsets within the value span (the
    // AemMatrixPayloadHeader fields shifted by the 4-byte descriptor head
    // the generic framing strips).
    static constexpr size_t MATRIX_REGION_BASE = offsetof(atdecc::aem::AemMatrixPayloadHeader, matrix_column);
    static constexpr size_t REGION_COLUMN_FIELD = offsetof(atdecc::aem::AemMatrixPayloadHeader, matrix_column) - MATRIX_REGION_BASE;
    static constexpr size_t REGION_ROW_FIELD = offsetof(atdecc::aem::AemMatrixPayloadHeader, matrix_row) - MATRIX_REGION_BASE;
    static constexpr size_t REGION_WIDTH_FIELD = offsetof(atdecc::aem::AemMatrixPayloadHeader, region_width) - MATRIX_REGION_BASE;
    static constexpr size_t REGION_HEIGHT_FIELD = offsetof(atdecc::aem::AemMatrixPayloadHeader, region_height) - MATRIX_REGION_BASE;
    static constexpr size_t REGION_REP_DIR_COUNT_FIELD =
        offsetof(atdecc::aem::AemMatrixPayloadHeader, rep_direction_value_count) - MATRIX_REGION_BASE;
    static constexpr size_t REGION_ITEM_OFFSET_FIELD =
        offsetof(atdecc::aem::AemMatrixPayloadHeader, item_offset) - MATRIX_REGION_BASE;
    static constexpr size_t MATRIX_REGION_HEADER_SIZE = atdecc::aem::AemMatrixPayloadHeader::LENGTH - MATRIX_REGION_BASE;

    // Sized for a 32x16 grid of 4-byte linear values with headroom for
    // 8-byte elements (a DSP routing matrix the size of a GALAXY 816's);
    // grids beyond this are rejected at state-init time, not truncated.
    static constexpr size_t MAX_MATRIX_VALUE_BYTES = 4096;

    /// The in-RAM value grid for one MATRIX descriptor (row-major).
    struct MatrixState
    {
        uint16_t descriptor_index{0};
        uint16_t width{0};
        uint16_t height{0};
        uint8_t elem_size{0};
        uint32_t offset{0};  ///< where its grid begins in matrix_bytes_
        uint32_t room{0};    ///< the octets its grid can take: 0 for a matrix whose grid is not kept
        bool seeded{false};  ///< whether the grid holds its cells yet
    };

    /// The grid @p state keeps, row-major.
    [[nodiscard]] auto matrix_values(MatrixState const& state) noexcept -> std::span<uint8_t>
    {
        return std::span<uint8_t>{matrix_bytes_}.subspan(state.offset, state.room);
    }

    /// The octets the grid of the MATRIX descriptor @p desc takes, or 0 for one that is not kept:
    /// a value type that is not linear, no cells, or more than MAX_MATRIX_VALUE_BYTES.
    [[nodiscard]] static auto matrix_grid_room(std::span<uint8_t const> const desc) noexcept -> uint32_t
    {
        if (desc.size() < atdecc::aem::DescriptorMatrix::LENGTH) {
            return 0;
        }
        auto const value_type = matrix_value_type(desc);
        auto const elem = static_cast<uint32_t>(atdecc::aem::control_value_element_size(value_type));
        // Two 16-bit counts: their product fits 32 bits.
        uint32_t const cells = uint32_t{read_u16(desc, MATRIX_WIDTH_FIELD)} * uint32_t{read_u16(desc, MATRIX_HEIGHT_FIELD)};
        return atdecc::aem::is_linear_value_type(value_type) ? matrix_grid_octets(cells, elem, MAX_MATRIX_VALUE_BYTES) : 0;
    }

    /// A state for each MATRIX the model declares, with the room its grid needs (the most of any
    /// configuration that has the index), then the octets they all take, allocated once. The grids
    /// are seeded when first used (find_or_init_matrix_state).
    void lay_out_matrix_values()
    {
        storage_.for_each_descriptor(
            atdecc::aem::DESCRIPTOR_MATRIX,
            [this](uint16_t /*configuration*/, uint16_t const index, std::span<uint8_t const> const desc) {
                auto* const state = find_or_push_state(matrix_states_, by_index(index), MatrixState{.descriptor_index = index});
                if (state != nullptr) {
                    state->room = std::max(state->room, matrix_grid_room(desc));
                }
            });
        size_t total = 0;
        for (auto& state : matrix_states_) {
            state.offset = static_cast<uint32_t>(total);
            total += state.room;
        }
        matrix_bytes_.resize(total);
    }

    /// Find (or lazily create from the blob) the value grid for @p ref.
    /// Returns nullptr when the blob has no such MATRIX, its value type is
    /// not linear, or the grid exceeds MAX_MATRIX_VALUE_BYTES. New grids
    /// seed every cell from the authored linear entry's `current` field.
    [[nodiscard]] auto find_or_init_matrix_state(DescriptorRef ref) noexcept -> MatrixState*
    {
        auto* const state = find_state(matrix_states_, by_index(ref.descriptor_index));
        if ((state == nullptr) || state->seeded) {
            return state;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (!has_room_for_grid(*state, *blob))) {
            return nullptr;
        }
        seed_matrix(*state, *blob);
        return state;
    }

    /// Whether the grid of the MATRIX descriptor @p desc is one that is kept and @p state has room for it.
    [[nodiscard]] static auto has_room_for_grid(MatrixState const& state, std::span<uint8_t const> const desc) noexcept -> bool
    {
        uint32_t const room = matrix_grid_room(desc);
        return (room != 0) && (room <= state.room);
    }

    /// The value type of the MATRIX descriptor @p desc, without its r and u bits.
    [[nodiscard]] static auto matrix_value_type(std::span<uint8_t const> const desc) noexcept -> uint16_t
    {
        return static_cast<uint16_t>(read_u16(desc, MATRIX_CONTROL_VALUE_TYPE_FIELD) & atdecc::aem::CONTROL_VALUE_TYPE_MASK);
    }

    /// Give @p state the dimensions of the MATRIX descriptor @p desc, a grid it has room for, and
    /// seed every cell from the authored linear entry's `current` field.
    void seed_matrix(MatrixState& state, std::span<uint8_t const> const desc) noexcept
    {
        size_t const elem = atdecc::aem::control_value_element_size(matrix_value_type(desc));
        state.width = read_u16(desc, MATRIX_WIDTH_FIELD);
        state.height = read_u16(desc, MATRIX_HEIGHT_FIELD);
        state.elem_size = static_cast<uint8_t>(elem);
        state.seeded = true;
        seed_matrix_cells(matrix_values(state), desc, elem);
    }

    /// Every @p elem-octet cell of @p grid set to the authored linear entry's `current` field of
    /// the MATRIX descriptor @p desc; left as it is when the descriptor ends before that field.
    static void seed_matrix_cells(std::span<uint8_t> const grid, std::span<uint8_t const> const desc, size_t const elem) noexcept
    {
        size_t const current_offset = read_u16(desc, MATRIX_VALUES_OFFSET_FIELD) + atdecc::aem::linear_entry_current_offset(elem);
        if ((current_offset + elem) > desc.size()) {
            return;
        }
        for (size_t cell = 0; ((cell + 1) * elem) <= grid.size(); ++cell) {
            span_copy(grid.subspan(cell * elem, elem), desc.subspan(current_offset, elem));
        }
    }

    /// Enumerate the region's cell grid offsets in `direction` order,
    /// starting after `item_offset` skipped cells, calling @p apply with
    /// (enumeration_index, byte_offset_into_values) for each remaining cell.
    template <typename Fn>
    static void for_each_region_cell(
        MatrixState const& state, MatrixRegion const& region, uint16_t const direction, uint16_t const item_offset, Fn apply)
    {
        size_t enumerated = 0;
        size_t applied = 0;
        size_t const total = size_t{region.width} * region.height;
        for (size_t i = 0; i < total; ++i) {
            uint16_t col{};
            uint16_t row{};
            if (direction == atdecc::aem::AemMatrixPayloadHeader::DIRECTION_VERTICAL) {
                col = static_cast<uint16_t>(region.column + (i / region.height));
                row = static_cast<uint16_t>(region.row + (i % region.height));
            } else {
                col = static_cast<uint16_t>(region.column + (i % region.width));
                row = static_cast<uint16_t>(region.row + (i / region.width));
            }
            if (enumerated++ < item_offset) {
                continue;
            }
            size_t const cell_off = ((size_t{row} * state.width) + col) * state.elem_size;
            if (!apply(applied, cell_off)) {
                return;
            }
            ++applied;
        }
    }

    /// A SET_MATRIX or GET_MATRIX region header (Clause 7.4.33, 7.4.34), read.
    struct RegionRequest
    {
        MatrixRegion region{};
        uint16_t item_offset{0};
        uint16_t direction{0};    ///< Table 7-146: 0 horizontal, 1 vertical
        uint16_t value_count{0};  ///< 0 in a GET_MATRIX: the whole (remaining) region
        bool rep{false};
    };

    /// The region header at the start of @p header, which holds MATRIX_REGION_HEADER_SIZE octets.
    [[nodiscard]] static auto read_region_request(std::span<uint8_t const> const header) noexcept -> RegionRequest
    {
        uint16_t const rep_dir_count = read_u16(header, REGION_REP_DIR_COUNT_FIELD);
        return RegionRequest{
            .region =
                {.column = read_u16(header, REGION_COLUMN_FIELD),
                 .row = read_u16(header, REGION_ROW_FIELD),
                 .width = read_u16(header, REGION_WIDTH_FIELD),
                 .height = read_u16(header, REGION_HEIGHT_FIELD)},
            .item_offset = read_u16(header, REGION_ITEM_OFFSET_FIELD),
            .direction = static_cast<uint16_t>(
                (rep_dir_count >> atdecc::aem::AemMatrixPayloadHeader::DIRECTION_SHIFT) &
                atdecc::aem::AemMatrixPayloadHeader::DIRECTION_MASK),
            .value_count = static_cast<uint16_t>(rep_dir_count & atdecc::aem::AemMatrixPayloadHeader::VALUE_COUNT_MASK),
            .rep = (rep_dir_count & atdecc::aem::AemMatrixPayloadHeader::REP_FLAG) != 0};
    }

    /// Whether @p request's region is a non-empty one inside @p state's grid, its direction one
    /// of the two, and its item_offset inside the region.
    [[nodiscard]] static auto region_fits(MatrixState const& state, RegionRequest const& request) noexcept -> bool
    {
        auto const& r = request.region;
        size_t const cells = size_t{r.width} * r.height;
        return (r.width != 0) && (r.height != 0) && ((r.column + r.width) <= state.width) && ((r.row + r.height) <= state.height) &&
            (request.direction <= atdecc::aem::AemMatrixPayloadHeader::DIRECTION_VERTICAL) && (request.item_offset < cells);
    }

    /// The cells of @p request's region after its item_offset.
    [[nodiscard]] static auto cells_left(RegionRequest const& request) noexcept -> size_t
    {
        return (size_t{request.region.width} * request.region.height) - request.item_offset;
    }

    /// Apply a SET_MATRIX region write (Clause 7.4.33). @p value is the
    /// payload after the 4-byte descriptor header: the 12-byte region header
    /// followed by value_count matrix point values.
    [[nodiscard]] auto set_matrix(DescriptorRef ref, std::span<uint8_t const> value) -> uint8_t
    {
        if (value.size() < MATRIX_REGION_HEADER_SIZE) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
        auto* const state = find_or_init_matrix_state(ref);
        if (state == nullptr) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        auto const request = read_region_request(value);
        auto const status = matrix_write_refusal(ref, *state, request, value.subspan(MATRIX_REGION_HEADER_SIZE));
        return status == atdecc::AEM_STATUS_SUCCESS ? write_region(*state, request, value.subspan(MATRIX_REGION_HEADER_SIZE))
                                                    : status;
    }

    /// Why the region write @p request with @p values cannot be made to @p state (SUCCESS when it
    /// can): a region that does not fit, no values, fewer values than it names, or the change
    /// callback's refusal. The callback is asked last, before the grid is changed.
    [[nodiscard]] auto matrix_write_refusal(
        DescriptorRef const ref, MatrixState const& state, RegionRequest const& request, std::span<uint8_t const> const values)
        -> uint8_t
    {
        size_t const elem = state.elem_size;
        if ((!region_fits(state, request)) || (request.value_count == 0) ||
            (values.size() < (size_t{request.value_count} * elem))) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
        if (!on_matrix_changed_) {
            return atdecc::AEM_STATUS_SUCCESS;
        }
        MatrixWrite const write{
            .region = request.region,
            .direction = request.direction,
            .item_offset = request.item_offset,
            .value_count = request.value_count,
            .rep = request.rep,
            .elem_size = static_cast<uint8_t>(elem),
            .values = values.first(size_t{request.value_count} * elem)};
        return on_matrix_changed_(ref.descriptor_index, write);
    }

    /// Write @p values into @p state's grid over @p request's region, repeating them when it says.
    auto write_region(MatrixState const& state, RegionRequest const& request, std::span<uint8_t const> const values) -> uint8_t
    {
        size_t const writes = request.rep ? cells_left(request) : std::min<size_t>(request.value_count, cells_left(request));
        auto const grid = matrix_values(state);
        for_each_region_cell(
            state, request.region, request.direction, request.item_offset, [&](size_t const n, size_t const cell_off) {
                if (n >= writes) {
                    return false;
                }
                span_copy(
                    grid.subspan(cell_off, state.elem_size),
                    values.subspan((n % request.value_count) * state.elem_size, state.elem_size));
                return true;
            });
        return atdecc::AEM_STATUS_SUCCESS;
    }

    /// Serve a GET_MATRIX region read (Clause 7.4.34). @p request is the
    /// command payload after the 4-byte descriptor header; the response
    /// value written to @p out echoes the 12-byte region header (with the
    /// actual returned count) followed by the region's current values.
    [[nodiscard]] auto get_matrix(DescriptorRef ref, std::span<uint8_t const> request, std::span<uint8_t> out) noexcept -> size_t
    {
        if ((request.size() < MATRIX_REGION_HEADER_SIZE) || (out.size() < MATRIX_REGION_HEADER_SIZE)) {
            return 0;
        }
        auto* const state = find_or_init_matrix_state(ref);
        auto const asked = read_region_request(request);
        if ((state == nullptr) || (!region_fits(*state, asked))) {
            return 0;
        }
        // value_count 0 reads the whole (remaining) region.
        size_t const count = asked.value_count == 0 ? cells_left(asked) : std::min<size_t>(asked.value_count, cells_left(asked));
        return read_region(*state, asked, count, request, out);
    }

    /// The GET_MATRIX response value for @p count cells of @p asked's region of @p state: @p header
    /// with the count, then the values. 0 when @p out cannot hold it.
    auto read_region(
        MatrixState const& state,
        RegionRequest const& asked,
        size_t const count,
        std::span<uint8_t const> const header,
        std::span<uint8_t> const out) noexcept -> size_t
    {
        size_t const elem = state.elem_size;
        if (out.size() < (MATRIX_REGION_HEADER_SIZE + (count * elem))) {
            return 0;
        }
        span_copy(out.first(MATRIX_REGION_HEADER_SIZE), header.first(MATRIX_REGION_HEADER_SIZE));
        write_u16(
            out,
            REGION_REP_DIR_COUNT_FIELD,
            static_cast<uint16_t>((asked.direction << atdecc::aem::AemMatrixPayloadHeader::DIRECTION_SHIFT) | count));
        copy_region_out(state, asked, count, out.subspan(MATRIX_REGION_HEADER_SIZE));
        return MATRIX_REGION_HEADER_SIZE + (count * elem);
    }

    /// @p count cells of @p asked's region of @p state, one after another into @p values_out.
    void copy_region_out(
        MatrixState const& state, RegionRequest const& asked, size_t const count, std::span<uint8_t> const values_out) noexcept
    {
        auto const grid = matrix_values(state);
        for_each_region_cell(state, asked.region, asked.direction, asked.item_offset, [&](size_t const n, size_t const cell_off) {
            if (n >= count) {
                return false;
            }
            span_copy(values_out.subspan(n * state.elem_size, state.elem_size), grid.subspan(cell_off, state.elem_size));
            return true;
        });
    }

    ModelTable<MatrixState> matrix_states_;
    std::pmr::vector<uint8_t> matrix_bytes_;  ///< every matrix's grid, laid out once
    statusbar::sg14::inplace_function<uint8_t(uint16_t, MatrixWrite const&), 64> on_matrix_changed_{};

    // MIXER built-in machinery. DescriptorMixer wire offsets (the value
    // trailer entry layout matches CONTROL/MATRIX: min, max, step,
    // default, current, unit, string).
    static constexpr size_t MIXER_CONTROL_VALUE_TYPE_FIELD = offsetof(atdecc::aem::DescriptorMixer, control_value_type);
    static constexpr size_t MIXER_VALUE_OFFSET_FIELD = offsetof(atdecc::aem::DescriptorMixer, value_offset);

    static constexpr size_t MAX_MIXER_VALUE_BYTES = 8;

    /// The in-RAM value for one MIXER descriptor.
    struct MixerState
    {
        uint16_t descriptor_index{0};
        uint8_t elem_size{0};
        std::array<uint8_t, MAX_MIXER_VALUE_BYTES> value{};
    };

    /// Find (or lazily create from the blob) the value state for @p ref.
    /// Returns nullptr when the blob has no such MIXER or its value type
    /// is not linear. New states seed from the authored linear entry's
    /// `current` field.
    [[nodiscard]] auto find_or_init_mixer_state(DescriptorRef ref) noexcept -> MixerState*
    {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        if (auto* const s = find_state(mixer_states_, by_index(ref.descriptor_index))) {
            return s;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorMixer::LENGTH)) {
            return nullptr;
        }
        auto const value_type =
            static_cast<uint16_t>(read_u16(*blob, MIXER_CONTROL_VALUE_TYPE_FIELD) & atdecc::aem::CONTROL_VALUE_TYPE_MASK);
        auto const elem = atdecc::aem::control_value_element_size(value_type);
        if ((!atdecc::aem::is_linear_value_type(value_type)) || (elem == 0) || (elem > MAX_MIXER_VALUE_BYTES)) {
            return nullptr;
        }
        MixerState state{.descriptor_index = ref.descriptor_index, .elem_size = static_cast<uint8_t>(elem), .value = {}};
        // Seed from the authored linear entry's `current` field.
        size_t const value_offset = read_u16(*blob, MIXER_VALUE_OFFSET_FIELD);
        size_t const current_offset = value_offset + atdecc::aem::linear_entry_current_offset(elem);
        if ((current_offset + elem) <= blob->size()) {
            span_copy(make_span(state.value, {.start = 0, .length = elem}), blob->subspan(current_offset, elem));
        }
        return mixer_states_.try_push_back(state);
    }

    /// Apply a SET_MIXER value write (Clause 7.4.31). @p value is the
    /// payload after the 4-byte AemMixerPayloadHeader: the mixer's new
    /// value (one element of its control_value_type).
    [[nodiscard]] auto set_mixer(DescriptorRef ref, std::span<uint8_t const> value) -> uint8_t
    {
        auto* const state = find_or_init_mixer_state(ref);
        if (state == nullptr) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        if (value.size() < state->elem_size) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
        auto const incoming = value.first(state->elem_size);
        if (on_mixer_changed_) {
            if (auto const status = on_mixer_changed_(ref.descriptor_index, incoming); status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
        }
        span_copy(make_span(state->value, {.start = 0, .length = state->elem_size}), incoming);
        return atdecc::AEM_STATUS_SUCCESS;
    }

    /// Serve a GET_MIXER value read (Clause 7.4.32): the stored value.
    [[nodiscard]] auto get_mixer(DescriptorRef ref, std::span<uint8_t> out) noexcept -> size_t { return mixer_value(ref, out); }

    ModelTable<MixerState> mixer_states_;
    statusbar::sg14::inplace_function<uint8_t(uint16_t, std::span<uint8_t const>), 64> on_mixer_changed_{};

    // STREAM lifecycle machinery (kit phase 5). DescriptorStream wire offsets.
    static constexpr size_t STREAM_CURRENT_FORMAT_FIELD = offsetof(atdecc::aem::DescriptorStream, current_format);
    static constexpr size_t STREAM_FORMATS_OFFSET_FIELD = offsetof(atdecc::aem::DescriptorStream, formats_offset);
    static constexpr size_t STREAM_NUMBER_OF_FORMATS_FIELD = offsetof(atdecc::aem::DescriptorStream, number_of_formats);

    /// Runtime state for one STREAM_INPUT/OUTPUT descriptor.
    struct StreamRuntimeState
    {
        uint16_t descriptor_type{0};
        uint16_t descriptor_index{0};
        bool has_format{false};
        ieee::Eui64 format{};  ///< runtime current_format (valid when has_format)
        bool stopped{false};   ///< STOP_STREAMING latched
    };

    [[nodiscard]] static auto is_stream_descriptor(uint16_t const descriptor_type) noexcept -> bool
    {
        return (descriptor_type == atdecc::aem::DESCRIPTOR_STREAM_INPUT) ||
            (descriptor_type == atdecc::aem::DESCRIPTOR_STREAM_OUTPUT);
    }

    [[nodiscard]] auto find_stream_state(uint16_t const descriptor_type, uint16_t const descriptor_index) const noexcept
        -> StreamRuntimeState const*
    {
        return find_state(stream_states_, by_stream(descriptor_type, descriptor_index));
    }

    /// Find (or lazily create) the runtime state for @p ref. Returns
    /// nullptr when the blob has no such stream or the table is full.
    [[nodiscard]] auto find_or_init_stream_state(DescriptorRef ref) noexcept -> StreamRuntimeState*
    {
        if (auto* const s = find_state(stream_states_, by_stream(ref.descriptor_type, ref.descriptor_index))) {
            return s;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorStream::MINIMUM_LENGTH)) {
            return nullptr;
        }
        return stream_states_.try_push_back(
            StreamRuntimeState{.descriptor_type = ref.descriptor_type, .descriptor_index = ref.descriptor_index});
    }

    /// True when @p format is the descriptor's authored current_format or
    /// one an entry of its stream_formats trailer describes: the entry
    /// itself, or with the AAF "up to" bit any channel count from one to the
    /// entry's (avtp::stream_format_covers). A @p format with that bit set
    /// is never one: IEEE 1722-2025 I.2.4 has it zero in a current format and
    /// in a SET_STREAM_FORMAT.
    [[nodiscard]] static auto stream_format_supported(std::span<uint8_t const> const blob, ieee::Eui64 const& format) noexcept
        -> bool
    {
        ieee::Eui64 authored{};
        span_load(authored, blob.subspan(STREAM_CURRENT_FORMAT_FIELD, 8));
        uint64_t const wanted = format.to_uint64();
        auto const describes = [wanted](ieee::Eui64 const& listed) {
            return avtp::stream_format_covers(listed.to_uint64(), wanted);
        };
        return describes(authored) ||
            blob_list_any<ieee::Eui64>(blob, STREAM_FORMATS_OFFSET_FIELD, STREAM_NUMBER_OF_FORMATS_FIELD, describes);
    }

    /// Apply a SET_STREAM_FORMAT (Clause 7.4.9). @p value is the payload
    /// after the 4-byte descriptor header: the requested 8-byte format.
    [[nodiscard]] auto set_stream_format(DescriptorRef ref, std::span<uint8_t const> value) -> uint8_t
    {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        if (value.size() < sizeof(ieee::Eui64)) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorStream::MINIMUM_LENGTH)) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        ieee::Eui64 format{};
        span_load(format, value.first(sizeof(ieee::Eui64)));
        if (!stream_format_supported(*blob, format)) {
            return atdecc::AEM_STATUS_NOT_SUPPORTED;
        }
        auto* const state = find_or_init_stream_state(ref);
        if (state == nullptr) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        if (on_stream_format_changed_) {
            if (auto const status = on_stream_format_changed_(ref.descriptor_type, ref.descriptor_index, format.to_uint64());
                status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
        }
        state->format = format;
        state->has_format = true;
        return atdecc::AEM_STATUS_SUCCESS;
    }

    /// Apply a START/STOP_STREAMING (Clause 7.4.35/7.4.36 of -2013
    /// numbering; streaming defaults to on, both directions idempotent).
    [[nodiscard]] auto set_streaming(DescriptorRef ref, bool const streaming) -> uint8_t
    {
        auto* const state = find_or_init_stream_state(ref);
        if (state == nullptr) {
            return atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
        }
        if (on_streaming_changed_) {
            if (auto const status = on_streaming_changed_(ref.descriptor_type, ref.descriptor_index, streaming);
                status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
        }
        state->stopped = !streaming;
        return atdecc::AEM_STATUS_SUCCESS;
    }

    ModelTable<StreamRuntimeState> stream_states_;
    statusbar::sg14::inplace_function<uint8_t(uint16_t, uint16_t, uint64_t), 64> on_stream_format_changed_{};
    statusbar::sg14::inplace_function<uint8_t(uint16_t, uint16_t, bool), 64> on_streaming_changed_{};

    // AUDIO_UNIT sampling-rate machinery. DescriptorAudioUnit wire offsets.
    static constexpr size_t AUDIO_UNIT_CURRENT_RATE_FIELD = offsetof(atdecc::aem::DescriptorAudioUnit, current_sampling_rate);
    static constexpr size_t AUDIO_UNIT_RATES_OFFSET_FIELD = offsetof(atdecc::aem::DescriptorAudioUnit, sampling_rates_offset);
    static constexpr size_t AUDIO_UNIT_RATES_COUNT_FIELD = offsetof(atdecc::aem::DescriptorAudioUnit, sampling_rates_count);

    /// The runtime sampling rate for one AUDIO_UNIT descriptor.
    struct SamplingRateState
    {
        uint16_t descriptor_index{0};
        uint32_t rate{0};
    };

    [[nodiscard]] auto find_sampling_rate_state(uint16_t const descriptor_index) const noexcept -> SamplingRateState const*
    {
        return find_state(sampling_rate_states_, by_index(descriptor_index));
    }

    /// Apply a SET_SAMPLING_RATE (Clause 7.4.21). @p value is the payload after the 4-byte
    /// descriptor header; the state is written only once the application's hook has accepted the rate.
    [[nodiscard]] auto set_sampling_rate(DescriptorRef ref, std::span<uint8_t const> value) -> uint8_t
    {  // NOLINT(statusbar-block-statements) the SET's checks and its write, in order
        auto const requested = listed_sampling_rate(ref, value);
        if (!requested) {
            return requested.error();
        }
        if (find_sampling_rate_state(ref.descriptor_index) == nullptr &&
            sampling_rate_states_.size() == sampling_rate_states_.capacity()) {
            return atdecc::AEM_STATUS_NO_RESOURCES;  // checked before the application re-clocks
        }
        if (auto const status = on_sampling_rate_changed_ ? on_sampling_rate_changed_(ref.descriptor_index, *requested)
                                                          : atdecc::AEM_STATUS_SUCCESS;
            status != atdecc::AEM_STATUS_SUCCESS) {
            return status;
        }
        auto const fresh = SamplingRateState{.descriptor_index = ref.descriptor_index, .rate = *requested};
        find_or_push_state(sampling_rate_states_, by_index(ref.descriptor_index), fresh)->rate = *requested;
        return atdecc::AEM_STATUS_SUCCESS;
    }

    /// The rate SET_SAMPLING_RATE's @p value asks for, if the AUDIO_UNIT @p ref lists it; else the
    /// AEM status refusing it.
    [[nodiscard]] auto listed_sampling_rate(DescriptorRef ref, std::span<uint8_t const> value) const
        -> std::expected<uint32_t, uint8_t>
    {  // NOLINT(statusbar-block-statements) the rate's checks, in order
        if (value.size() < 4) {
            return std::unexpected(atdecc::AEM_STATUS_BAD_ARGUMENTS);
        }
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if ((!blob.has_value()) || (blob->size() < atdecc::aem::DescriptorAudioUnit::LENGTH)) {
            return std::unexpected(atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
        }
        ieee::quadlet_t requested{0};
        span_load(requested, value.first(4));
        ieee::quadlet_t authored{0};
        span_load(authored, blob->subspan(AUDIO_UNIT_CURRENT_RATE_FIELD, 4));
        bool const listed = authored == requested ||
            blob_list_contains(*blob, AUDIO_UNIT_RATES_OFFSET_FIELD, AUDIO_UNIT_RATES_COUNT_FIELD, requested);
        return listed ? std::expected<uint32_t, uint8_t>{requested.get()} : std::unexpected(atdecc::AEM_STATUS_NOT_SUPPORTED);
    }

    ModelTable<SamplingRateState> sampling_rate_states_;
    statusbar::sg14::inplace_function<uint8_t(uint16_t, uint32_t), 64> on_sampling_rate_changed_{};

    /// Load the descriptor bytes for `ref` into `desc` via
    /// span_load_padded. Returns false if the storage doesn't have a
    /// descriptor for `ref`. Used by every on_get_* override.
    template <typename T>
    auto load(DescriptorRef ref, T& desc) const noexcept -> bool
    {
        auto blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if (!blob.has_value()) {
            return false;
        }
        span_load_padded(desc, *blob);
        // READ_DESCRIPTOR agrees with SET_NAME for every descriptor that has an object_name.
        if constexpr (requires { apply_object_name(ref, desc.object_name); }) {
            apply_object_name(ref, desc.object_name);
        }
        return true;
    }

    /// True if @p ref names the ENTITY's group_name (descriptor_index 0, name_index 1) and the
    /// user names are managed.
    [[nodiscard]] auto manages_group_name_field(DescriptorRef const ref, uint16_t const name_index) const noexcept -> bool
    {
        return manage_user_names_ && (ref.descriptor_type == atdecc::aem::DESCRIPTOR_ENTITY) && (ref.descriptor_index == 0) &&
            (name_index == 1);
    }

    /// The group name in force: the one a SET_NAME gave, else the authored one.
    [[nodiscard]] auto group_name() const noexcept -> std::optional<AtdeccString>
    {
        DescriptorEntity entity{};
        if (group_name_.has_value() || (!load(DescriptorRef{.descriptor_type = atdecc::aem::DESCRIPTOR_ENTITY}, entity))) {
            return group_name_;
        }
        return entity.group_name;
    }

    /// @p status of a name change, the owner told when it took.
    auto told_names_changed(uint8_t const status) -> uint8_t
    {
        if ((status == atdecc::AEM_STATUS_SUCCESS) && on_names_changed_) {
            on_names_changed_();
        }
        return status;
    }

    /// The descriptor types Milan v1.3 5.3.13 lists an object_name of, and the jacks: 5.4.2.11 and
    /// 5.4.2.12 have SET_NAME and GET_NAME serve every name the entity's descriptors hold.
    static constexpr std::array<uint16_t, 14> USER_NAMED_TYPES{
        atdecc::aem::DESCRIPTOR_CONFIGURATION,
        atdecc::aem::DESCRIPTOR_AUDIO_UNIT,
        atdecc::aem::DESCRIPTOR_STREAM_INPUT,
        atdecc::aem::DESCRIPTOR_STREAM_OUTPUT,
        atdecc::aem::DESCRIPTOR_JACK_INPUT,
        atdecc::aem::DESCRIPTOR_JACK_OUTPUT,
        atdecc::aem::DESCRIPTOR_AVB_INTERFACE,
        atdecc::aem::DESCRIPTOR_CLOCK_SOURCE,
        atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER,
        atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN,
        atdecc::aem::DESCRIPTOR_CONTROL,
        atdecc::aem::DESCRIPTOR_TIMING,
        atdecc::aem::DESCRIPTOR_PTP_INSTANCE,
        atdecc::aem::DESCRIPTOR_PTP_PORT};

    [[nodiscard]] static constexpr auto user_named(uint16_t const descriptor_type) noexcept -> bool
    {
        return std::ranges::find(USER_NAMED_TYPES, descriptor_type) != USER_NAMED_TYPES.end();
    }

    /// True if @p ref names the entity's single entity_name (ENTITY descriptor,
    /// descriptor_index 0, name_index 0) and built-in management is enabled.
    [[nodiscard]] auto manages_entity_name_field(DescriptorRef const ref, uint16_t const name_index) const noexcept -> bool
    {
        return manage_entity_name_ && (ref.descriptor_type == atdecc::aem::DESCRIPTOR_ENTITY) && (ref.descriptor_index == 0) &&
            (name_index == 0);
    }

    // ---- Managed object_names (see the public section) --------------------

    /// The four widget descriptor types whose object_name (offset 4) the
    /// built-in management renames.
    [[nodiscard]] static constexpr auto object_name_renameable(uint16_t const descriptor_type) noexcept -> bool
    {
        return (descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL) ||
            (descriptor_type == atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR) || (descriptor_type == atdecc::aem::DESCRIPTOR_MATRIX) ||
            (descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL_BLOCK);
    }

    /// True when built-in object-name management answers for @p ref's
    /// name_index — a renameable type, name_index 0, and the descriptor
    /// actually exists in storage.
    [[nodiscard]] auto manages_object_name_field(DescriptorRef const ref, uint16_t const name_index) const noexcept -> bool
    {
        bool const managed = (manage_object_names_ && object_name_renameable(ref.descriptor_type)) ||
            (manage_user_names_ && user_named(ref.descriptor_type));
        return managed && (name_index == 0) &&
            storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index).has_value();
    }

    /// The blob's authored object_name for @p ref (offset 4 in every
    /// renameable type).
    [[nodiscard]] auto authored_object_name(DescriptorRef const ref) const noexcept -> std::optional<AtdeccString>
    {
        auto const blob = storage_.get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        constexpr size_t OBJECT_NAME_AT = 4;
        if ((!blob.has_value()) || (blob->size() < (OBJECT_NAME_AT + AtdeccString::LENGTH))) {
            return std::nullopt;
        }
        AtdeccString name{};
        std::copy(blob->begin() + OBJECT_NAME_AT, blob->begin() + OBJECT_NAME_AT + AtdeccString::LENGTH, name.value.begin());
        return name;
    }

    /// Overlay the RAM override (when set) onto a loaded descriptor's name.
    void apply_object_name(DescriptorRef const ref, AtdeccString& name) const noexcept
    {
        if (auto const* over = object_name_override(ref.descriptor_type, ref.descriptor_index)) {
            name = *over;
        }
    }

    auto apply_object_name_override(DescriptorRef const ref, AtdeccString const& name) -> uint8_t
    {
        auto* const it = std::find_if(object_names_.begin(), object_names_.end(), [&](ObjectNameState const& s) {
            return (s.descriptor_type == ref.descriptor_type) && (s.descriptor_index == ref.descriptor_index);
        });
        if (name.length() == 0) {
            // Empty name: clear back to the authored object_name.
            if (it != object_names_.end()) {
                object_names_.erase(it);
            }
            return atdecc::AEM_STATUS_SUCCESS;
        }
        if (it != object_names_.end()) {
            it->name = name;
            return atdecc::AEM_STATUS_SUCCESS;
        }
        auto const* const added = object_names_.try_push_back(
            {.descriptor_type = ref.descriptor_type, .descriptor_index = ref.descriptor_index, .name = name});
        return added != nullptr ? atdecc::AEM_STATUS_SUCCESS : atdecc::AEM_STATUS_NO_RESOURCES;
    }

    /// How many objects of @p storage's model can be given a name of their own: every descriptor
    /// of a type user_named() or object_name_renameable() takes in, each index counted once.
    [[nodiscard]] static auto nameable_descriptors(DescriptorStorage const& storage) noexcept -> size_t
    {
        constexpr std::array<uint16_t, 3> RENAMEABLE_ONLY{
            atdecc::aem::DESCRIPTOR_SIGNAL_SELECTOR, atdecc::aem::DESCRIPTOR_MATRIX, atdecc::aem::DESCRIPTOR_CONTROL_BLOCK};
        size_t named = 0;
        for (auto const type : USER_NAMED_TYPES) {
            named += storage.distinct_indexes(type);
        }
        for (auto const type : RENAMEABLE_ONLY) {
            named += storage.distinct_indexes(type);
        }
        return named;
    }

    void map_value_tables(MemoryMap& map, std::string_view const at) const
    {
        map.table(at, "control states", control_states_, MemoryKind::model, "CONTROL descriptors");
        map.table(at, "control values", control_bytes_, MemoryKind::model, "each CONTROL's value octets");
        map.table(at, "control knowledge", control_knowledge_, MemoryKind::model, "CONTROL descriptors");
        map.table(at, "matrix states", matrix_states_, MemoryKind::model, "MATRIX descriptors");
        map.table(at, "matrix values", matrix_bytes_, MemoryKind::model, "each MATRIX's grid");
    }
    void map_state_tables(MemoryMap& map, std::string_view const at) const
    {
        map.table(at, "selector states", selector_states_, MemoryKind::model, "SIGNAL_SELECTOR descriptors");
        map.table(at, "clock domain states", clock_domain_states_, MemoryKind::model, "CLOCK_DOMAIN descriptors");
        map.table(at, "AVB interface states", avb_interface_runtime_, MemoryKind::model, "AVB_INTERFACE descriptors");
        map.table(at, "mixer states", mixer_states_, MemoryKind::model, "MIXER descriptors");
        map.table(at, "stream states", stream_states_, MemoryKind::model, "STREAM_INPUT and STREAM_OUTPUT descriptors");
        map.table(at, "sampling rate states", sampling_rate_states_, MemoryKind::model, "AUDIO_UNIT descriptors");
    }

    DescriptorStorage storage_;
    AtdeccString entity_name_{};
    AtdeccString configured_entity_name_{};  ///< manage_entity_name()'s seed
    bool manage_entity_name_{false};
    bool manage_object_names_{false};
    bool manage_user_names_{false};
    std::optional<AtdeccString> group_name_{};
    statusbar::sg14::inplace_function<void(), 64> on_names_changed_{};
    uint32_t added_entity_capabilities_{0};
    ModelTable<ObjectNameState> object_names_;
    statusbar::sg14::inplace_function<uint8_t(AtdeccString const&), 64> on_entity_name_changed_{};
    NameChangedFn on_name_changed_{};
};

}  // namespace statusbar::nanoavb
