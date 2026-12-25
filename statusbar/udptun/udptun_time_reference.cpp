// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_time_reference.hpp"

#include <algorithm>
#include <system_error>
#include <utility>

namespace statusbar::udptun {

void TimeReferenceMenu::offer(std::string_view const name, Maker maker)
{
    if (!offers(name)) {
        entries_.push_back(Entry{.name = std::string{name}, .maker = std::move(maker)});
    }
}

auto TimeReferenceMenu::offers(std::string_view const name) const noexcept -> bool
{
    return find(name) != nullptr;
}

auto TimeReferenceMenu::make(std::string_view const name) const -> StatusValue<std::unique_ptr<TimeReference>>
{
    Entry const* const entry = find(name);
    if (entry == nullptr) {
        return std::unexpected{std::make_error_code(std::errc::not_supported)};
    }
    return entry->maker();
}

auto TimeReferenceMenu::names() const -> std::string
{
    std::string all{};
    for (Entry const& entry : entries_) {
        all += all.empty() ? "" : ", ";
        all += entry.name;
    }
    return all;
}

auto TimeReferenceMenu::find(std::string_view const name) const noexcept -> Entry const*
{
    auto const found = std::ranges::find_if(entries_, [name](Entry const& entry) { return entry.name == name; });
    return (found == entries_.end()) ? nullptr : &*found;
}

}  // namespace statusbar::udptun
