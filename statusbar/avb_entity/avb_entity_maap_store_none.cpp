// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The MAAP range where the build keeps no state: STATUSBAR_STATE_STORE=none (avb's
/// cmake/avb_platform_choices.cmake). Every start draws a range afresh.

#include "statusbar/avb_entity/avb_entity_maap.hpp"

#include <optional>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

auto save_maap_range(std::string_view const /*path*/, SavedMaapRange const& /*range*/) -> Status
{
    return failure(std::make_error_code(std::errc::not_supported));
}

auto load_maap_range(std::string_view const /*path*/) -> std::optional<SavedMaapRange>
{
    return std::nullopt;
}

}  // namespace statusbar::avb_entity
