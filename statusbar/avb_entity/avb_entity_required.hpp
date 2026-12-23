#pragma once
/// @file avb_entity_required.hpp
/// @brief A member of a parameter struct that has to be given.
///
/// A struct of named parameters is made with designated initializers, and a member left out of
/// those takes its default without a word. Required<T> has no default: a struct made without one
/// of these members does not compile.

#include <type_traits>
#include <utility>

namespace statusbar::avb_entity {

/// One parameter of type T that has to be given where its struct is made. It is given as the bare
/// value (`.rate = 48'000`), by the conversions a function parameter of type T takes, and read as
/// `.value`.
template <typename T>
struct Required
{
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions) given as the bare value
    constexpr Required(T given) noexcept(std::is_nothrow_move_constructible_v<T>)
        : value{std::move(given)}
    {}

    T value;
};

}  // namespace statusbar::avb_entity
