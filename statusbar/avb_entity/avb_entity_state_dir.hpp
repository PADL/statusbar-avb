#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Where an entity keeps what must outlast a restart: its power-on state.
///
/// A machine has one state directory, which the installation makes
/// (/var/lib/statusbar-avb from the package). Each entity keeps its own in a
/// directory inside it named by its entity ID, sixteen lowercase hex digits
/// with no separators, so entities of different programs on one machine
/// never share a file:
///
///     <state.dir>/<entity ID>/clock-sources
///     <state.dir>/<entity ID>/listener-bindings
///     <state.dir>/<entity ID>/maap-range
///     <state.dir>/<entity ID>/stream-formats
///
/// One file per kind of saved state; a new kind is a new file name here.
///
/// Every kind of node on one interface has the same entity ID, and what a
/// controller set on one model means nothing on another: a name, a clock
/// source index or a binding would land on whatever descriptor has that
/// index there. So the directory also says whose its files are:
///
///     <state.dir>/<entity ID>/model               the entity model ID they were saved for
///     <state.dir>/<entity ID>/model-<model ID>/   the same kinds of file, of another model
///
/// An entity that starts as another model than `model` names sets the files
/// of one model aside in that model's directory, and takes back its own from
/// an earlier run (settle_entity_state_for_model). A model that went by
/// another ID before knows its files by that ID too. A model with no files
/// of its own takes a copy of those set aside that still fit it: the file
/// `descriptors` records the model the files were saved for
/// (avb_entity_state_carry.hpp). What is the entity's
/// whatever its model stays where it is: its name, its MAAP blocks, and what
/// its stream outputs last declared to the bridges.
///
/// Whether any of it is kept is the build's choice (STATUSBAR_STATE_STORE,
/// avb's cmake/avb_platform_choices.cmake): files, the default, keeps it in
/// these files (avb_entity_state_store.cpp); none keeps nothing
/// (avb_entity_state_store_none.cpp), for a board with no file system.

#include "statusbar/avb_entity/avb_entity_state_carry.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

/// The state directory of the installed tools; the package creates it.
inline constexpr std::string_view DEFAULT_ENTITY_STATE_DIR{"/var/lib/statusbar-avb"};

/// The files of an entity's state directory, one per kind of saved state.
namespace entity_state_file {
/// The audio mappings of the stream ports that have dynamic ones (Milan v1.3 5.3.10.1, 5.3.9.1),
/// in the form avb_entity_audio_mappings_file.hpp reads.
inline constexpr std::string_view AUDIO_MAPPINGS{"audio-mappings"};
/// The entity name a controller set (Milan v1.3 5.3.13), in the form avb_entity_entity_name_file.hpp reads.
inline constexpr std::string_view ENTITY_NAME{"entity-name"};
/// The current values of the CONTROLs the entity keeps across a restart (AvbEntityKit::keep_control_value),
/// in the form avb_entity_control_values_file.hpp reads.
inline constexpr std::string_view CONTROL_VALUES{"control-values"};
/// The clock domains' chosen clock sources (Milan v1.3 5.3.11.1), in the form avb_entity_clock_sources.hpp reads.
inline constexpr std::string_view CLOCK_SOURCES{"clock-sources"};
/// What the Milan vendor unique commands set: the system unique id and each clock domain's media
/// clock reference settings (Milan v1.3 5.4.4.2, 5.4.4.4), in the form avb_entity_milan_settings_file.hpp reads.
inline constexpr std::string_view MILAN_SETTINGS{"milan-settings"};
/// The stream outputs' presentation time offsets a controller set (Milan v1.3 5.3.7.6), in the form
/// avb_entity_max_transit_times_file.hpp reads.
inline constexpr std::string_view MAX_TRANSIT_TIMES{"max-transit-times"};
/// The stream inputs' bindings (Milan v1.3 5.3.8.3), in the form avb_entity_listener_bindings.hpp reads.
inline constexpr std::string_view LISTENER_BINDINGS{"listener-bindings"};
/// The MAAP block last defended, probed first at the next start.
inline constexpr std::string_view MAAP_RANGE{"maap-range"};
/// The audio units' sampling rates a controller set (Milan v1.3 5.3.5.1), in the form
/// avb_entity_sampling_rates_file.hpp reads.
inline constexpr std::string_view SAMPLING_RATES{"sampling-rates"};
/// The streams' current formats (Milan v1.3 5.3.7.1, 5.3.8.1), in the form avb_entity_stream_formats_file.hpp reads.
inline constexpr std::string_view STREAM_FORMATS{"stream-formats"};
/// The Talker Advertise each stream output last declared (IEEE 802.1Q 35.2.2.8), in the form
/// avb_entity_talker_advertises.hpp reads.
inline constexpr std::string_view TALKER_ADVERTISES{"talker-advertises"};
/// The group name and the object names a controller set (Milan v1.3 5.3.13), in the form
/// avb_entity_user_names_file.hpp reads.
inline constexpr std::string_view USER_NAMES{"user-names"};
}  // namespace entity_state_file

/// The name of an entity's own directory: its entity ID as sixteen lowercase hex digits.
[[nodiscard]] inline auto entity_state_dir_name(ieee::Eui64 const& entity_id) -> std::string
{
    // By hand, so a build that formats nothing else links no std::format.
    constexpr std::string_view HEX_DIGITS{"0123456789abcdef"};
    uint64_t const id = entity_id.to_uint64();
    std::string name(16, '0');
    for (size_t digit = 0; digit < name.size(); ++digit) {
        name[name.size() - 1 - digit] = HEX_DIGITS[(id >> (4 * digit)) & 0xFU];
    }
    return name;
}

/// Whether this build keeps an entity's state across a restart: true for STATUSBAR_STATE_STORE=files,
/// false for none, which finds nothing saved and saves nothing.
[[nodiscard]] auto entity_state_is_kept() noexcept -> bool;

/// @p entity_id's directory inside @p state_dir, named and not made: where
/// the entity's state is when it has saved any.
[[nodiscard]] auto entity_state_dir_path(std::string const& state_dir, ieee::Eui64 const& entity_id) -> std::string;

/// @p entity_id's directory inside @p state_dir, made when it is not there yet.
/// @p state_dir itself is the installation's to make: with none there this
/// fails with no_such_file_or_directory and makes nothing. Other failures are
/// the directory's own (permission_denied for one the caller may not write).
[[nodiscard]] auto ensure_entity_state_dir(std::string const& state_dir, ieee::Eui64 const& entity_id) -> StatusValue<std::string>;

/// Whether @p entity_dir is a directory there now: whether the entity has saved any state.
[[nodiscard]] auto entity_state_dir_exists(std::string const& entity_dir) -> bool;

/// The file of an entity's directory that names the model its files were saved for.
inline constexpr std::string_view ENTITY_STATE_MODEL_FILE{"model"};
/// What the directory of another model's files is called, before that model's ID.
inline constexpr std::string_view ENTITY_STATE_OTHER_MODEL_PREFIX{"model-"};
/// The file of an entity's directory that records the descriptors of that model, which goes
/// where the model's files go.
inline constexpr std::string_view ENTITY_STATE_DESCRIPTORS_FILE{"descriptors"};

/// The kinds of saved state that only the model they were saved for can use: each names
/// descriptors by index. The other kinds are the entity's whatever model it runs.
inline constexpr std::array ENTITY_STATE_KINDS_OF_ONE_MODEL{
    entity_state_file::AUDIO_MAPPINGS,
    entity_state_file::CLOCK_SOURCES,
    entity_state_file::CONTROL_VALUES,
    entity_state_file::LISTENER_BINDINGS,
    entity_state_file::MAX_TRANSIT_TIMES,
    entity_state_file::MILAN_SETTINGS,
    entity_state_file::SAMPLING_RATES,
    entity_state_file::STREAM_FORMATS,
    entity_state_file::USER_NAMES,
};

/// The model an entity runs, as its saved state knows it.
struct EntityStateOwner
{
    /// Its entity model ID: whose the directory's files are, in its `model` file.
    ieee::Eui64 model_id{};
    /// IDs the same model went by before (earlier_derived_entity_model_ids): files saved under one
    /// of them are this model's.
    std::span<ieee::Eui64 const> earlier_model_ids{};
    /// Its descriptors (model_descriptors_of): recorded beside its files, and what another
    /// model's files are held to before any is carried over. Empty records nothing and takes
    /// nothing.
    std::span<ModelDescriptor const> descriptors{};
};

/// What settle_entity_state_for_model() found in an entity's directory.
struct EntityStateModel
{
    /// The model the files were saved for, as its `model` file had it; empty for a directory no
    /// model had claimed (one written before there was such a file, or a new one).
    std::string previous{};
    /// The files were another model's and are set aside in its directory.
    bool set_aside{false};
    /// The files were this model's, saved under an earlier ID of its own, and stay.
    bool under_earlier_id{false};
    /// How many of the files set aside still fit this model and were copied back for it.
    size_t carried_over{0};

    auto operator==(EntityStateModel const&) const noexcept -> bool = default;
};

/// Make the files of the entity directory @p entity_dir those of the model @p owner, before any of
/// them is read: a directory no model had claimed is this model's from now on, its files kept (they
/// are from before the directory said whose they were); files saved under an earlier ID of this
/// model stay, and `model` names them by its ID of now; another model's files are set aside in
/// `model-<its ID>`, and this model's own come back from `model-<this ID>`, or from the directory
/// of an earlier ID of its own, when it left any. A model that left none takes a copy of each
/// file set aside that still fits it (avb_entity_state_carry.hpp): the copies are made after
/// `model` is written, so a start cut short carries less and loses nothing.
/// Fails with what the file system said, and with io_error where `model` cannot be written
/// (a directory that is not there).
[[nodiscard]] auto settle_entity_state_for_model(std::string const& entity_dir, EntityStateOwner const& owner)
    -> StatusValue<EntityStateModel>;

/// The path of the file @p name in the entity's directory @p entity_dir.
[[nodiscard]] auto entity_state_file_path(std::string const& entity_dir, std::string_view name) -> std::string;

}  // namespace statusbar::avb_entity
