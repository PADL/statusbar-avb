// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// What an entity saves across a restart, kept in the files of its state directory:
/// STATUSBAR_STATE_STORE=files, the default (avb's cmake/avb_platform_choices.cmake). Each kind's
/// text form is its header's; this file reads and writes them, and makes and settles the directory
/// (avb_entity_state_dir.hpp). A build with no file system takes avb_entity_state_store_none.cpp,
/// and links none of this.

#include "statusbar/avb_entity/avb_entity_audio_mappings_file.hpp"
#include "statusbar/avb_entity/avb_entity_clock_sources.hpp"
#include "statusbar/avb_entity/avb_entity_control_values_file.hpp"
#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/avb_entity/avb_entity_max_transit_times_file.hpp"
#include "statusbar/avb_entity/avb_entity_milan_settings_file.hpp"
#include "statusbar/avb_entity/avb_entity_sampling_rates_file.hpp"
#include "statusbar/avb_entity/avb_entity_state_dir.hpp"
#include "statusbar/avb_entity/avb_entity_stream_formats_file.hpp"
#include "statusbar/avb_entity/avb_entity_talker_advertises.hpp"
#include "statusbar/avb_entity/avb_entity_user_names_file.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

auto entity_state_is_kept() noexcept -> bool
{
    return true;
}

auto entity_state_dir_path(std::string const& state_dir, ieee::Eui64 const& entity_id) -> std::string
{
    return (std::filesystem::path{state_dir} / entity_state_dir_name(entity_id)).string();
}

auto ensure_entity_state_dir(std::string const& state_dir, ieee::Eui64 const& entity_id) -> StatusValue<std::string>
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

namespace {

/// The model @p dir's `model` file names: sixteen hex digits. nullopt for no file, or one that
/// holds anything else.
auto read_model(std::filesystem::path const& dir) -> std::optional<std::string>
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
auto write_model(std::filesystem::path const& dir, std::string const& model) -> std::error_code
{
    std::FILE* const f = std::fopen((dir / ENTITY_STATE_MODEL_FILE).c_str(), "wb");
    bool const written = f != nullptr && std::fputs((model + "\n").c_str(), f) >= 0;
    bool const closed = f != nullptr && std::fclose(f) == 0;
    return written && closed ? std::error_code{} : std::make_error_code(std::errc::io_error);
}

/// Move each file of one model that is in @p from to @p to. The first failure ends it.
auto move_model_files(std::filesystem::path const& from, std::filesystem::path const& to) -> std::error_code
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
auto take_back(std::filesystem::path const& own, std::filesystem::path const& dir) -> std::error_code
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

/// The directory in @p dir of the files of the model named @p model.
auto directory_of(std::filesystem::path const& dir, std::string const& model) -> std::filesystem::path
{
    return dir / (std::string{ENTITY_STATE_OTHER_MODEL_PREFIX} + model);
}

/// Whether @p owner's model went by the ID @p name names.
auto went_by(EntityStateOwner const& owner, std::string const& name) -> bool
{
    return std::ranges::any_of(
        owner.earlier_model_ids, [&name](ieee::Eui64 const& id) { return entity_state_dir_name(id) == name; });
}

/// The directory @p owner's model left files in on an earlier run: its own, else the first there is
/// of an ID it went by before, else its own, which is not there.
auto own_directory(std::filesystem::path const& dir, EntityStateOwner const& owner) -> std::filesystem::path
{
    std::error_code ignored;
    auto const own = directory_of(dir, entity_state_dir_name(owner.model_id));
    if (std::filesystem::exists(own, ignored)) {
        return own;
    }
    for (auto const& earlier : owner.earlier_model_ids) {
        if (auto const of_earlier = directory_of(dir, entity_state_dir_name(earlier));
            std::filesystem::exists(of_earlier, ignored)) {
            return of_earlier;
        }
    }
    return own;
}

/// @p dir's files are model @p was's and the entity is now @p owner's: set them aside in @p was's
/// directory, and take back what @p owner's model left in its own.
auto change_model(std::filesystem::path const& dir, std::string const& was, EntityStateOwner const& owner) -> std::error_code
{
    std::error_code error;
    auto const aside = directory_of(dir, was);
    std::filesystem::create_directory(aside, error);
    error = error ? error : move_model_files(dir, aside);
    return error ? error : take_back(own_directory(dir, owner), dir);
}

/// Make @p dir @p owner's: the files of another model it named, if any, change places with
/// @p owner's own, and `model` says so last, so a start cut short is done again by the next.
auto claim(std::filesystem::path const& dir, std::optional<std::string> const& others, EntityStateOwner const& owner)
    -> std::error_code
{
    std::error_code const moved = others ? change_model(dir, *others, owner) : std::error_code{};
    return moved ? moved : write_model(dir, entity_state_dir_name(owner.model_id));
}

/// What @p dir's `model` file says of its files, for the model @p owner. Nothing is changed.
auto found_in(std::filesystem::path const& dir, EntityStateOwner const& owner) -> EntityStateModel
{
    auto const was = read_model(dir);
    bool const own = was == entity_state_dir_name(owner.model_id);
    bool const under_earlier_id = !own && was.has_value() && went_by(owner, *was);
    return EntityStateModel{
        .previous = was.value_or(std::string{}),
        .set_aside = was.has_value() && !own && !under_earlier_id,
        .under_earlier_id = under_earlier_id};
}

}  // namespace

auto settle_entity_state_for_model(std::string const& entity_dir, EntityStateOwner const& owner) -> StatusValue<EntityStateModel>
{
    std::filesystem::path const dir{entity_dir};
    auto const found = found_in(dir, owner);
    if (found.previous == entity_state_dir_name(owner.model_id)) {
        return found;
    }
    auto const others = found.set_aside ? std::optional<std::string>{found.previous} : std::nullopt;
    if (std::error_code const error = claim(dir, others, owner)) {
        return failure(error);
    }
    return found;
}

auto entity_state_file_path(std::string const& entity_dir, std::string_view const name) -> std::string
{
    return (std::filesystem::path{entity_dir} / name).string();
}

auto entity_state_dir_exists(std::string const& entity_dir) -> bool
{
    std::error_code error;
    return std::filesystem::is_directory(entity_dir, error);
}

auto load_audio_mappings(std::string const& path) -> StatusValue<SavedAudioMappings>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedAudioMappings{});
    }
    return parse_audio_mappings(*text);
}

auto save_audio_mappings(std::string const& path, SavedAudioMappings const& saved) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_audio_mappings(saved));
}

auto load_clock_sources(std::string const& path) -> StatusValue<SavedClockSources>
{
    auto const text = listener_bindings_detail::read_file(path);
    return text.has_value() ? parse_clock_sources(*text) : success(SavedClockSources{});
}

auto save_clock_sources(std::string const& path, std::span<SavedClockSource const> const sources) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_clock_sources(sources));
}

auto load_control_values(std::string const& path) -> StatusValue<SavedControlValues>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedControlValues{});
    }
    return parse_control_values(*text);
}

auto save_control_values(std::string const& path, std::span<SavedControlValue const> const values) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_control_values(values));
}

auto load_entity_name(std::string const& path) -> StatusValue<std::optional<atdecc::aem::AtdeccString>>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(std::optional<atdecc::aem::AtdeccString>{});
    }
    auto const name = parse_entity_name(*text);
    if (!name.has_value()) {
        return failure(name.error());
    }
    return success(std::optional{*name});
}

auto save_entity_name(std::string const& path, atdecc::aem::AtdeccString const& name) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_entity_name(name));
}

auto load_listener_bindings(std::string const& path) -> StatusValue<ListenerBindings>
{
    auto const text = listener_bindings_detail::read_file(path);
    return text.has_value() ? parse_listener_bindings(*text) : success(ListenerBindings{});
}

auto load_saved_listener_bindings(std::string const& path) -> StatusValue<SavedListenerBindings>
{
    auto const text = listener_bindings_detail::read_file(path);
    return text.has_value() ? parse_saved_listener_bindings(*text) : success(SavedListenerBindings{});
}

auto save_listener_bindings(std::string const& path, std::span<ListenerBinding const> const bindings) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_listener_bindings(bindings));
}

auto save_milan_listener_bindings(std::string const& path, std::span<SavedListenerBinding const> const bindings) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_milan_listener_bindings(bindings));
}

auto load_max_transit_times(std::string const& path) -> StatusValue<SavedMaxTransitTimes>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedMaxTransitTimes{});
    }
    return parse_max_transit_times(*text);
}

auto save_max_transit_times(std::string const& path, std::span<SavedMaxTransitTime const> const times) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_max_transit_times(times));
}

auto load_milan_settings(std::string const& path) -> StatusValue<SavedMilanSettings>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedMilanSettings{});
    }
    return parse_milan_settings(*text);
}

auto save_milan_settings(std::string const& path, SavedMilanSettings const& settings) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_milan_settings(settings));
}

auto load_sampling_rates(std::string const& path) -> StatusValue<SavedSamplingRates>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedSamplingRates{});
    }
    return parse_sampling_rates(*text);
}

auto save_sampling_rates(std::string const& path, std::span<SavedSamplingRate const> const rates) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_sampling_rates(rates));
}

auto load_stream_formats(std::string const& path) -> StatusValue<SavedStreamFormats>
{
    auto const text = listener_bindings_detail::read_file(path);
    return text.has_value() ? parse_stream_formats(*text) : success(SavedStreamFormats{});
}

auto save_stream_formats(std::string const& path, std::span<SavedStreamFormat const> const formats) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_stream_formats(formats));
}

auto load_talker_advertises(std::string const& path) -> StatusValue<SavedTalkerAdvertises>
{
    auto const text = listener_bindings_detail::read_file(path);
    return text.has_value() ? parse_talker_advertises(*text) : success(SavedTalkerAdvertises{});
}

auto save_talker_advertises(std::string const& path, std::span<SavedTalkerAdvertise const> const streams) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_talker_advertises(streams));
}

auto load_user_names(std::string const& path) -> StatusValue<SavedUserNames>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedUserNames{});
    }
    return parse_user_names(*text);
}

auto save_user_names(std::string const& path, SavedUserNames const& names) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_user_names(names));
}

}  // namespace statusbar::avb_entity
