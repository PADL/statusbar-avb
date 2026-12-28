#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file atdecc_descriptor_storage_file.hpp
/// @brief Loading a descriptor storage blob from a file, with a limit on its size.

#include "statusbar/buffer/stream_utils.hpp"
#include "statusbar/status/status.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <system_error>
#include <vector>

namespace statusbar::atdecc::aem {

/// The largest file a blob is loaded from, in octets. A blob is some tens of kilobytes; what
/// reports more than this is not one, and no room is asked for it.
inline constexpr std::streamoff MAX_DESCRIPTOR_STORAGE_FILE_BYTES = std::streamoff{64} * 1024 * 1024;

/// The octets to read of a file whose end is at @p end, the position of a stream opened at its end.
/// Nothing when the position is not known (below zero) or is past MAX_DESCRIPTOR_STORAGE_FILE_BYTES.
[[nodiscard]] constexpr auto descriptor_storage_file_size(std::streamoff const end) noexcept -> std::optional<size_t>
{
    if ((end < 0) || (end > MAX_DESCRIPTOR_STORAGE_FILE_BYTES)) {
        return std::nullopt;
    }
    return static_cast<size_t>(end);
}

/// The error for a file at @p path that did not open: that there is none, or that it could not be read.
[[nodiscard]] inline auto descriptor_storage_open_error(std::filesystem::path const& path) -> std::errc
{
    std::error_code ignored{};
    return std::filesystem::exists(path, ignored) ? std::errc::io_error : std::errc::no_such_file_or_directory;
}

/// The whole of the file at @p path. An error when it does not open, when it does not read to its
/// end, and std::errc::file_too_large when descriptor_storage_file_size() refuses its size.
[[nodiscard]] inline auto load_descriptor_storage_file(std::filesystem::path const& path) -> StatusValue<std::vector<uint8_t>>
{
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    auto const size = file ? descriptor_storage_file_size(file.tellg()) : std::nullopt;
    if (!size.has_value()) {
        return failure(file ? std::errc::file_too_large : descriptor_storage_open_error(path));
    }
    std::vector<uint8_t> data(*size);
    if (!statusbar::stream_read(file.seekg(0), data)) {
        return failure(std::errc::io_error);
    }
    return data;
}

}  // namespace statusbar::atdecc::aem
