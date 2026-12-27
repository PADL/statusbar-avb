#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_blob_file.hpp
/// @brief How much of a model's file a tool loads.

#include <cstddef>
#include <ios>
#include <optional>

namespace statusbar::avb_entity {

/// The largest file a model is loaded from, in octets. A model is some tens of kilobytes; what
/// reports more than this is not one, and no room is asked for it.
inline constexpr std::streamoff MAX_BLOB_FILE_BYTES = std::streamoff{64} * 1024 * 1024;

/// The octets to read of a file whose end is at @p end, the position of a stream opened at its end.
/// Nothing when the position is not known (below zero) or is past MAX_BLOB_FILE_BYTES.
[[nodiscard]] constexpr auto blob_file_size(std::streamoff const end) noexcept -> std::optional<size_t>
{
    if ((end < 0) || (end > MAX_BLOB_FILE_BYTES)) {
        return std::nullopt;
    }
    return static_cast<size_t>(end);
}

}  // namespace statusbar::avb_entity
