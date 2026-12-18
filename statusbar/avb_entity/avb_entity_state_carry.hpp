#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// What of one model's saved state another model may take.
///
/// Most of what an entity saves names descriptors by index, so the files of
/// one model are set aside when the entity starts as another
/// (avb_entity_state_dir.hpp). A model that was only edited is another model
/// too, and most of what was saved for it still names the same descriptors.
/// To tell, the directory keeps a record of the model its files were saved
/// for, the file `descriptors`: one line for each descriptor, with a hash of
/// it. When the model changes, a saved file is carried over to the new model
/// where every descriptor its lines name is the same in both.
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-model-descriptors v1
///   <configuration index> <descriptor type> <descriptor index> <hash as 16 hex digits>
///
/// The numbers are decimal. The parse and serialize pair and the rules are
/// pure (strings and spans only) and unit-tested; the file I/O is the state
/// store's (avb_entity_state_store.cpp).

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/avb_entity/avb_entity_user_names_file.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace statusbar::avb_entity {

/// One descriptor of a model as its saved state knows it: which it is, and a
/// hash of everything a controller reads of it (model_descriptors_of() in
/// avb_entity_identity.hpp).
struct ModelDescriptor
{
    uint16_t configuration{0};
    uint16_t type{0};
    uint16_t index{0};
    uint64_t hash{0};

    auto operator<=>(ModelDescriptor const&) const noexcept = default;
};

/// The descriptors of one model.
using ModelDescriptors = std::vector<ModelDescriptor>;

inline constexpr std::string_view MODEL_DESCRIPTORS_MAGIC = "statusbar-model-descriptors v1";

/// More lines than this fail the file: no model has as many descriptors.
inline constexpr size_t MAX_MODEL_DESCRIPTORS = 16384;

namespace state_carry_detail {

/// One line after the magic, nullopt when malformed.
[[nodiscard]] inline auto parse_line(std::string_view line) -> std::optional<ModelDescriptor>
{
    ModelDescriptor found{};
    bool const ok = listener_bindings_detail::take_number(line, found.configuration, 10, false) &&
        listener_bindings_detail::take_number(line, found.type, 10, false) &&
        listener_bindings_detail::take_number(line, found.index, 10, false) && line.size() == 16 &&
        listener_bindings_detail::take_number(line, found.hash, 16, true);
    return ok ? std::optional{found} : std::nullopt;
}

/// Whether @p a and @p b are the same descriptor of their models, whatever its hash.
[[nodiscard]] constexpr auto same_place(ModelDescriptor const& a, ModelDescriptor const& b) noexcept -> bool
{
    return a.configuration == b.configuration && a.type == b.type && a.index == b.index;
}

/// One line after the magic into @p descriptors; false when malformed, a second line for one
/// descriptor, or one too many.
[[nodiscard]] inline auto take_line(std::string_view const line, ModelDescriptors& descriptors) -> bool
{
    auto const found = parse_line(line);
    if (!found.has_value() || descriptors.size() >= MAX_MODEL_DESCRIPTORS) {
        return false;
    }
    bool const again = std::ranges::any_of(descriptors, [&found](ModelDescriptor const& d) { return same_place(d, *found); });
    descriptors.push_back(*found);
    return !again;
}

inline constexpr std::array<uint16_t, 6> AUDIO_MAPPINGS_TYPES{
    atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT,
    atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT,
    atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER,
    atdecc::aem::DESCRIPTOR_AUDIO_MAP,
    atdecc::aem::DESCRIPTOR_STREAM_INPUT,
    atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
inline constexpr std::array<uint16_t, 2> CLOCK_SOURCES_TYPES{
    atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, atdecc::aem::DESCRIPTOR_CLOCK_SOURCE};
inline constexpr std::array<uint16_t, 1> CONTROL_VALUES_TYPES{atdecc::aem::DESCRIPTOR_CONTROL};
inline constexpr std::array<uint16_t, 1> LISTENER_BINDINGS_TYPES{atdecc::aem::DESCRIPTOR_STREAM_INPUT};
inline constexpr std::array<uint16_t, 1> MAX_TRANSIT_TIMES_TYPES{atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
inline constexpr std::array<uint16_t, 1> MILAN_SETTINGS_TYPES{atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN};
inline constexpr std::array<uint16_t, 1> SAMPLING_RATES_TYPES{atdecc::aem::DESCRIPTOR_AUDIO_UNIT};
inline constexpr std::array<uint16_t, 2> STREAM_FORMATS_TYPES{
    atdecc::aem::DESCRIPTOR_STREAM_INPUT, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};

}  // namespace state_carry_detail

/// A kind of saved state (a name in ENTITY_STATE_KINDS_OF_ONE_MODEL) and the types of the
/// descriptors its lines name, or whose fields decide what a line means.
struct EntityStateKindTypes
{
    std::string_view kind{};
    std::span<uint16_t const> types{};
};

/// The kinds carried over whole, each when the descriptors of its types are unchanged
/// (descriptors_unchanged). `user-names` is the one kind not here: a name is carried object by
/// object (user_names_that_fit).
inline constexpr std::array<EntityStateKindTypes, 8> ENTITY_STATE_KINDS_CARRIED_WHOLE{{
    {.kind = "audio-mappings", .types = state_carry_detail::AUDIO_MAPPINGS_TYPES},
    {.kind = "clock-sources", .types = state_carry_detail::CLOCK_SOURCES_TYPES},
    {.kind = "control-values", .types = state_carry_detail::CONTROL_VALUES_TYPES},
    {.kind = "listener-bindings", .types = state_carry_detail::LISTENER_BINDINGS_TYPES},
    {.kind = "max-transit-times", .types = state_carry_detail::MAX_TRANSIT_TIMES_TYPES},
    {.kind = "milan-settings", .types = state_carry_detail::MILAN_SETTINGS_TYPES},
    {.kind = "sampling-rates", .types = state_carry_detail::SAMPLING_RATES_TYPES},
    {.kind = "stream-formats", .types = state_carry_detail::STREAM_FORMATS_TYPES},
}};

/// The kind carried over name by name.
inline constexpr std::string_view ENTITY_STATE_KIND_CARRIED_BY_NAME{"user-names"};

/// Whether the model of @p now holds the descriptor @p was as it was: the same place, the same hash.
[[nodiscard]] inline auto holds_unchanged(std::span<ModelDescriptor const> const now, ModelDescriptor const& was) noexcept -> bool
{
    return std::ranges::find(now, was) != now.end();
}

/// Whether what was saved for the model of @p was, in a file whose lines name descriptors of
/// @p types, still fits the model of @p now: every descriptor of those types that the first
/// model had is unchanged in the second, which may have more of them. Never for an empty
/// @p was: files with no record of their model fit nothing that can be known.
[[nodiscard]] inline auto descriptors_unchanged(
    std::span<ModelDescriptor const> const was,
    std::span<ModelDescriptor const> const now,
    std::span<uint16_t const> const types) noexcept -> bool
{
    auto const unchanged = [now, types](ModelDescriptor const& d) {
        return !std::ranges::contains(types, d.type) || holds_unchanged(now, d);
    };
    return !was.empty() && std::ranges::all_of(was, unchanged);
}

/// Whether the object @p type @p index of the model of @p was is unchanged in the model of
/// @p now, in every configuration that had it. Never for an object the first model did not have.
[[nodiscard]] inline auto object_unchanged(
    std::span<ModelDescriptor const> const was,
    std::span<ModelDescriptor const> const now,
    uint16_t const type,
    uint16_t const index) noexcept -> bool
{
    auto const is_it = [type, index](ModelDescriptor const& d) { return d.type == type && d.index == index; };
    auto const unchanged = [now, is_it](ModelDescriptor const& d) { return !is_it(d) || holds_unchanged(now, d); };
    return std::ranges::any_of(was, is_it) && std::ranges::all_of(was, unchanged);
}

/// The names of @p saved, saved for the model of @p was, that the model of @p now takes: the
/// group name, which is the device's, and the name of each object that is unchanged
/// (object_unchanged). Nothing for an empty @p was.
[[nodiscard]] inline auto user_names_that_fit(
    SavedUserNames const& saved, std::span<ModelDescriptor const> const was, std::span<ModelDescriptor const> const now)
    -> SavedUserNames
{
    SavedUserNames fit{};
    if (was.empty()) {
        return fit;
    }
    fit.group = saved.group;
    std::ranges::copy_if(saved.objects, std::back_inserter(fit.objects), [was, now](SavedObjectName const& object) {
        return object_unchanged(was, now, object.descriptor_type, object.descriptor_index);
    });
    return fit;
}

/// Serialize @p descriptors to the form of the file.
[[nodiscard]] inline auto serialize_model_descriptors(std::span<ModelDescriptor const> const descriptors) -> std::string
{
    std::string out{MODEL_DESCRIPTORS_MAGIC};
    out.push_back('\n');
    for (auto const& d : descriptors) {
        char line[64];
        auto const n = std::snprintf(
            line,
            sizeof(line),
            "%u %u %u %016llx\n",
            static_cast<unsigned>(d.configuration),
            static_cast<unsigned>(d.type),
            static_cast<unsigned>(d.index),
            static_cast<unsigned long long>(d.hash));
        listener_bindings_detail::append_line(out, line, n);
    }
    return out;
}

/// Parse the file's text. An unknown magic or a malformed line fails the whole of it: a record
/// that cannot be trusted whole says nothing of what fits.
[[nodiscard]] inline auto parse_model_descriptors(std::string_view text) -> StatusValue<ModelDescriptors>
{
    ModelDescriptors descriptors{};
    if (entity_name_detail::take_content_line(text) != MODEL_DESCRIPTORS_MAGIC) {
        return failure(std::errc::illegal_byte_sequence);
    }
    for (auto line = entity_name_detail::take_content_line(text); !line.empty();
         line = entity_name_detail::take_content_line(text)) {
        if (!state_carry_detail::take_line(line, descriptors)) {
            return failure(std::errc::illegal_byte_sequence);
        }
    }
    return success(std::move(descriptors));
}

}  // namespace statusbar::avb_entity
