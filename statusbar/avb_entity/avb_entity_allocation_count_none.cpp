// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// No count: the program keeps the operator new and delete it has (STATUSBAR_ALLOCATION_COUNT=none).

#include "statusbar/avb_entity/avb_entity_allocation_count.hpp"

#include <cstddef>
#include <optional>

namespace statusbar::avb_entity {

void start_allocation_count()
{}

auto stop_allocation_count() -> std::optional<size_t>
{
    return std::nullopt;
}

}  // namespace statusbar::avb_entity
