#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Tool options for the limits of atdecc_controller_limits.hpp.

#include "statusbar/args/args.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_limits.hpp"
#include "statusbar/avtp/avtp_option_check.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace statusbar::atdecc_tools {

/// The largest limit an option takes. A number far past it is a mistake.
inline constexpr int64_t LIMIT_OPTION_MAX = 1'000'000'000;

/// Add the option @p name, a whole number from 1 to LIMIT_OPTION_MAX, that sets
/// @p limit. Its default is what @p limit holds now.
/// @param name  the option's name; a string that outlives @p check
inline void add_limit_spec(
    args::ArgumentSpecs& specs,
    avtp::OptionCheck& check,
    std::string_view const name,
    std::string_view const description,
    size_t& limit)
{
    specs.add<int64_t>(name, description, static_cast<int64_t>(limit), [&check, &limit, name](auto v) {
        limit = static_cast<size_t>(check.within<int64_t>(name, v, 1, LIMIT_OPTION_MAX));
    });
}

/// The options that set ControllerLimits.
inline void add_controller_limit_specs(args::ArgumentSpecs& specs, avtp::OptionCheck& check, ControllerLimits& limits)
{
    add_limit_spec(
        specs, check, "max-descriptors-per-type", "Most descriptors of one type read from an entity", limits.descriptors_per_type);
    add_limit_spec(
        specs,
        check,
        "max-descriptors-per-configuration",
        "Most descriptors read from an entity's configuration",
        limits.descriptors_per_configuration);
    add_limit_spec(
        specs,
        check,
        "max-streams-per-entity",
        "Most stream inputs, and most stream outputs, kept of an entity",
        limits.streams_per_entity);
}

}  // namespace statusbar::atdecc_tools
