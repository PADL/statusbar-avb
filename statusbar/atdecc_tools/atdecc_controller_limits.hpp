#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// How much of what the network says a controller keeps.
///
/// An entity's ADPDU and its CONFIGURATION descriptor say how many streams
/// and descriptors it has, and an ACMP response can name any listener. Each
/// component that keeps something for every one of them is given a limits
/// struct when it is made. At a limit the new item is refused, what is held
/// stays, and the refusal is counted.
///
/// The limits are plain values: a program sets its own without building this
/// library again, and one it leaves alone has the default.

#include "statusbar/ieee/ieee.hpp"

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace statusbar::atdecc_tools {

/// What ControllerSimple keeps for each entity.
struct ControllerLimits
{
    /// Descriptors of one type read from one configuration. A processor proxy
    /// with 55,268 CONTROLs is a real model.
    size_t descriptors_per_type{60'000};
    /// Descriptors read from one configuration: those its descriptor_counts
    /// list, over all types, and those they own.
    size_t descriptors_per_configuration{100'000};
    /// Stream inputs of one entity, and as many stream outputs.
    size_t streams_per_entity{256};
};

/// What the controller's text display keeps.
struct ControllerTuiLimits
{
    /// Rows for the stream inputs of one entity, and as many for its outputs.
    size_t streams_per_entity{256};
    /// Connections listed.
    size_t connections{4'096};
    /// Mappings listed for the audio map on show.
    size_t mappings{4'096};
};

/// What the Enumerator walks.
struct EnumeratorLimits
{
    /// Entities walked.
    size_t entities{1'024};
    /// Descriptors of one type read from one configuration.
    size_t descriptors_per_type{60'000};
    /// Descriptors read from one entity, over all its configurations.
    size_t descriptors_per_entity{100'000};
};

/// Which limit of ControllerLimits was reached.
enum class ControllerLimit : uint8_t
{
    DescriptorsPerType,
    DescriptorsPerConfiguration,
    StreamsPerEntity,
};

/// The number of values of ControllerLimit.
inline constexpr size_t CONTROLLER_LIMIT_COUNT = 3;

/// The limit's name: that of its tool option, without the leading max-.
[[nodiscard]] constexpr auto controller_limit_name(ControllerLimit const limit) noexcept -> std::string_view
{
    switch (limit) {
        case ControllerLimit::DescriptorsPerType:
            return "descriptors-per-type";
        case ControllerLimit::DescriptorsPerConfiguration:
            return "descriptors-per-configuration";
        case ControllerLimit::StreamsPerEntity:
            return "streams-per-entity";
    }
    return "unknown";
}

/// An entity has more of something than the controller keeps. Told once for
/// each limit and entity, until the entity departs or reboots.
struct LimitReachedEvent
{
    ieee::Eui64 entity_id{};
    ControllerLimit limit{ControllerLimit::DescriptorsPerType};
    size_t maximum{0};  ///< the limit's value
};

/// One line for a log or a status bar.
[[nodiscard]] inline auto to_string(LimitReachedEvent const& event) -> std::string
{
    return std::format(
        "{} has more than is kept: the limit {} is {}",
        ieee::to_string(event.entity_id).view(),
        controller_limit_name(event.limit),
        event.maximum);
}

}  // namespace statusbar::atdecc_tools
