// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// What an entity saves across a restart where the build keeps nothing: STATUSBAR_STATE_STORE=none
/// (avb's cmake/avb_platform_choices.cmake), for a board with no file system. There is no state
/// directory and no file in one: every path is empty, so the kit saves nothing and finds nothing
/// saved, and a start begins as a first start does. A load finds nothing, as for a file that is not
/// there; a save that is asked for all the same says not_supported. Nothing here opens a file, so
/// the build links no file system for its state. avb_entity_state_store.cpp is the files choice.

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

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

namespace {

/// What a save says when the build keeps nothing.
auto not_kept() -> Status
{
    return failure(std::make_error_code(std::errc::not_supported));
}

}  // namespace

auto entity_state_is_kept() noexcept -> bool
{
    return false;
}

auto entity_state_dir_path(std::string const& /*state_dir*/, ieee::Eui64 const& /*entity_id*/) -> std::string
{
    return {};
}

auto ensure_entity_state_dir(std::string const& /*state_dir*/, ieee::Eui64 const& /*entity_id*/) -> StatusValue<std::string>
{
    return failure(std::make_error_code(std::errc::not_supported));
}

auto entity_state_dir_exists(std::string const& /*entity_dir*/) -> bool
{
    return false;
}

auto settle_entity_state_for_model(std::string const& /*entity_dir*/, EntityStateOwner const& /*owner*/)
    -> StatusValue<EntityStateModel>
{
    return EntityStateModel{};
}

auto entity_state_file_path(std::string const& /*entity_dir*/, std::string_view const /*name*/) -> std::string
{
    return {};
}

auto load_audio_mappings(std::string const& /*path*/) -> StatusValue<SavedAudioMappings>
{
    return success(SavedAudioMappings{});
}

auto save_audio_mappings(std::string const& /*path*/, SavedAudioMappings const& /*saved*/) -> Status
{
    return not_kept();
}

auto load_clock_sources(std::string const& /*path*/) -> StatusValue<SavedClockSources>
{
    return success(SavedClockSources{});
}

auto save_clock_sources(std::string const& /*path*/, std::span<SavedClockSource const> const /*sources*/) -> Status
{
    return not_kept();
}

auto load_control_values(std::string const& /*path*/) -> StatusValue<SavedControlValues>
{
    return success(SavedControlValues{});
}

auto save_control_values(std::string const& /*path*/, std::span<SavedControlValue const> const /*values*/) -> Status
{
    return not_kept();
}

auto load_entity_name(std::string const& /*path*/) -> StatusValue<std::optional<atdecc::aem::AtdeccString>>
{
    return success(std::optional<atdecc::aem::AtdeccString>{});
}

auto save_entity_name(std::string const& /*path*/, atdecc::aem::AtdeccString const& /*name*/) -> Status
{
    return not_kept();
}

auto load_listener_bindings(std::string const& /*path*/) -> StatusValue<ListenerBindings>
{
    return success(ListenerBindings{});
}

auto load_saved_listener_bindings(std::string const& /*path*/) -> StatusValue<SavedListenerBindings>
{
    return success(SavedListenerBindings{});
}

auto save_listener_bindings(std::string const& /*path*/, std::span<ListenerBinding const> const /*bindings*/) -> Status
{
    return not_kept();
}

auto save_milan_listener_bindings(std::string const& /*path*/, std::span<SavedListenerBinding const> const /*bindings*/) -> Status
{
    return not_kept();
}

auto load_max_transit_times(std::string const& /*path*/) -> StatusValue<SavedMaxTransitTimes>
{
    return success(SavedMaxTransitTimes{});
}

auto save_max_transit_times(std::string const& /*path*/, std::span<SavedMaxTransitTime const> const /*times*/) -> Status
{
    return not_kept();
}

auto load_milan_settings(std::string const& /*path*/) -> StatusValue<SavedMilanSettings>
{
    return success(SavedMilanSettings{});
}

auto save_milan_settings(std::string const& /*path*/, SavedMilanSettings const& /*settings*/) -> Status
{
    return not_kept();
}

auto load_sampling_rates(std::string const& /*path*/) -> StatusValue<SavedSamplingRates>
{
    return success(SavedSamplingRates{});
}

auto save_sampling_rates(std::string const& /*path*/, std::span<SavedSamplingRate const> const /*rates*/) -> Status
{
    return not_kept();
}

auto load_stream_formats(std::string const& /*path*/) -> StatusValue<SavedStreamFormats>
{
    return success(SavedStreamFormats{});
}

auto save_stream_formats(std::string const& /*path*/, std::span<SavedStreamFormat const> const /*formats*/) -> Status
{
    return not_kept();
}

auto load_talker_advertises(std::string const& /*path*/) -> StatusValue<SavedTalkerAdvertises>
{
    return success(SavedTalkerAdvertises{});
}

auto save_talker_advertises(std::string const& /*path*/, std::span<SavedTalkerAdvertise const> const /*streams*/) -> Status
{
    return not_kept();
}

auto load_user_names(std::string const& /*path*/) -> StatusValue<SavedUserNames>
{
    return success(SavedUserNames{});
}

auto save_user_names(std::string const& /*path*/, SavedUserNames const& /*names*/) -> Status
{
    return not_kept();
}

}  // namespace statusbar::avb_entity
