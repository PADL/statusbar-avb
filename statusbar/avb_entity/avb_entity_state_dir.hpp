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
/// an earlier run (settle_entity_state_for_model). What is the entity's
/// whatever its model stays where it is: its name, its MAAP blocks, and what
/// its stream outputs last declared to the bridges.

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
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

/// @p entity_id's directory inside @p state_dir, named and not made: where
/// the entity's state is when it has saved any.
[[nodiscard]] inline auto entity_state_dir_path(std::string const& state_dir, ieee::Eui64 const& entity_id) -> std::string
{
    return (std::filesystem::path{state_dir} / entity_state_dir_name(entity_id)).string();
}

/// @p entity_id's directory inside @p state_dir, made when it is not there yet.
/// @p state_dir itself is the installation's to make: with none there this
/// fails with no_such_file_or_directory and makes nothing. Other failures are
/// the directory's own (permission_denied for one the caller may not write).
[[nodiscard]] inline auto ensure_entity_state_dir(std::string const& state_dir, ieee::Eui64 const& entity_id)
    -> StatusValue<std::string>
{
    std::error_code error;
    if (state_dir.empty() || !std::filesystem::is_directory(state_dir, error)) {
        return failure(std::errc::no_such_file_or_directory);
    }
    auto const dir = std::filesystem::path{state_dir} / entity_state_dir_name(entity_id);
    std::filesystem::create_directory(dir, error);
    if (error) {
        return failure(error);
    }
    return dir.string();
}

/// The file of an entity's directory that names the model its files were saved for.
inline constexpr std::string_view ENTITY_STATE_MODEL_FILE{"model"};
/// What the directory of another model's files is called, before that model's ID.
inline constexpr std::string_view ENTITY_STATE_OTHER_MODEL_PREFIX{"model-"};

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

/// What settle_entity_state_for_model() found in an entity's directory.
struct EntityStateModel
{
    /// The model the files were saved for, as its `model` file had it; empty for a directory no
    /// model had claimed (one written before there was such a file, or a new one).
    std::string previous{};
    /// The files were another model's and are set aside in its directory.
    bool set_aside{false};

    auto operator==(EntityStateModel const&) const noexcept -> bool = default;
};

namespace entity_state_detail {

/// The model @p dir's `model` file names: sixteen hex digits. nullopt for no file, or one that
/// holds anything else.
[[nodiscard]] inline auto read_model(std::filesystem::path const& dir) -> std::optional<std::string>
{
    char text[17]{};
    std::FILE* const f = std::fopen((dir / ENTITY_STATE_MODEL_FILE).c_str(), "rb");
    if (f != nullptr) {
        (void)std::fread(text, 1, 16, f);
        (void)std::fclose(f);
    }
    // A shorter file leaves zeros, which are no hex digits.
    bool const hex = std::ranges::all_of(
        std::string_view{text, 16}, [](char const c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    return hex ? std::optional<std::string>{std::string{text, 16}} : std::nullopt;
}

/// Write @p model to @p dir's `model` file.
[[nodiscard]] inline auto write_model(std::filesystem::path const& dir, std::string const& model) -> std::error_code
{
    std::FILE* const f = std::fopen((dir / ENTITY_STATE_MODEL_FILE).c_str(), "wb");
    bool const written = f != nullptr && std::fputs((model + "\n").c_str(), f) >= 0;
    bool const closed = f != nullptr && std::fclose(f) == 0;
    return written && closed ? std::error_code{} : std::make_error_code(std::errc::io_error);
}

/// Move each file of one model that is in @p from to @p to. The first failure ends it.
[[nodiscard]] inline auto move_model_files(std::filesystem::path const& from, std::filesystem::path const& to) -> std::error_code
{
    std::error_code error;
    for (auto const kind : ENTITY_STATE_KINDS_OF_ONE_MODEL) {
        if (!error && std::filesystem::exists(from / kind, error)) {
            std::filesystem::rename(from / kind, to / kind, error);
        }
    }
    return error;
}

/// Take back into @p dir the files a model left in its own directory @p own, which goes when it
/// is empty. Nothing to do where there is no such directory.
[[nodiscard]] inline auto take_back(std::filesystem::path const& own, std::filesystem::path const& dir) -> std::error_code
{
    std::error_code error;
    if (!std::filesystem::exists(own, error)) {
        return error;
    }
    error = move_model_files(own, dir);
    std::error_code ignored;
    std::filesystem::remove(own, ignored);
    return error;
}

/// @p dir's files are model @p was's and the entity is now @p model: set them aside in @p was's
/// directory, and take back what @p model left in its own.
[[nodiscard]] inline auto change_model(std::filesystem::path const& dir, std::string const& was, std::string const& model)
    -> std::error_code
{
    std::error_code error;
    auto const aside = dir / (std::string{ENTITY_STATE_OTHER_MODEL_PREFIX} + was);
    std::filesystem::create_directory(aside, error);
    error = error ? error : move_model_files(dir, aside);
    return error ? error : take_back(dir / (std::string{ENTITY_STATE_OTHER_MODEL_PREFIX} + model), dir);
}

/// Make @p dir model @p model's: the files of the model it named, if any, change places with
/// @p model's own, and `model` says so last, so a start cut short is done again by the next.
[[nodiscard]] inline auto claim(std::filesystem::path const& dir, std::optional<std::string> const& was, std::string const& model)
    -> std::error_code
{
    std::error_code const moved = was ? change_model(dir, *was, model) : std::error_code{};
    return moved ? moved : write_model(dir, model);
}

}  // namespace entity_state_detail

/// Make the files of the entity directory @p entity_dir those of model @p model_id, before any of
/// them is read: a directory no model had claimed is this model's from now on, its files kept (they
/// are from before the directory said whose they were); another model's files are set aside in
/// `model-<its ID>`, and this model's own come back from `model-<this ID>` when it left any.
/// Fails with what the file system said, and with io_error where `model` cannot be written
/// (a directory that is not there).
[[nodiscard]] inline auto settle_entity_state_for_model(std::string const& entity_dir, ieee::Eui64 const& model_id)
    -> StatusValue<EntityStateModel>
{
    std::filesystem::path const dir{entity_dir};
    std::string const model = entity_state_dir_name(model_id);
    auto const was = entity_state_detail::read_model(dir);
    std::error_code const error = was == model ? std::error_code{} : entity_state_detail::claim(dir, was, model);
    if (error) {
        return failure(error);
    }
    return EntityStateModel{.previous = was.value_or(std::string{}), .set_aside = was.has_value() && was != model};
}

/// The path of the file @p name in the entity's directory @p entity_dir.
[[nodiscard]] inline auto entity_state_file_path(std::string const& entity_dir, std::string_view const name) -> std::string
{
    return (std::filesystem::path{entity_dir} / name).string();
}

}  // namespace statusbar::avb_entity
