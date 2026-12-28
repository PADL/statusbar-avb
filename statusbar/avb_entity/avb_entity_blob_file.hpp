#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_blob_file.hpp
/// @brief How much of a model's file a tool loads.

#include "statusbar/atdecc/atdecc_descriptor_storage_file.hpp"

#include <cstddef>
#include <ios>
#include <optional>

namespace statusbar::avb_entity {

/// The largest file a model is loaded from, in octets.
inline constexpr std::streamoff MAX_BLOB_FILE_BYTES = atdecc::aem::MAX_DESCRIPTOR_STORAGE_FILE_BYTES;

/// The octets to read of a file whose end is at @p end: atdecc::aem::descriptor_storage_file_size().
[[nodiscard]] constexpr auto blob_file_size(std::streamoff const end) noexcept -> std::optional<size_t>
{
    return atdecc::aem::descriptor_storage_file_size(end);
}

}  // namespace statusbar::avb_entity
