// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The MAAP range an entity keeps across a restart, in a file: STATUSBAR_STATE_STORE=files, the
/// default (avb's cmake/avb_platform_choices.cmake).

#include "statusbar/avb_entity/avb_entity_maap.hpp"
#include "statusbar/buffer/file_descriptor.hpp"
#include "statusbar/buffer/file_write.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace statusbar::avb_entity {

auto save_maap_range(std::string_view const path, SavedMaapRange const& range) -> Status
{
    std::string const text = encode_maap_range(range);
    return write_file_durably(path, make_const_span(text));
}

auto load_maap_range(std::string_view const path) -> std::optional<SavedMaapRange>
{
    FileDescriptor const fd{::open(std::string{path}.c_str(), O_RDONLY | O_CLOEXEC)};
    std::array<char, 64> text{};  // the one line is 20 octets; anything near the buffer's size is not ours
    ssize_t const got = fd.valid() ? ::read(fd.get(), text.data(), text.size()) : -1;
    if (got <= 0 || static_cast<size_t>(got) >= text.size()) {
        return std::nullopt;
    }
    return decode_maap_range(std::string_view{text.data(), static_cast<size_t>(got)});
}

}  // namespace statusbar::avb_entity
