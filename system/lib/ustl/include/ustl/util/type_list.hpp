/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef USTL_UTIL_TYPE_LIST_HPP
#define USTL_UTIL_TYPE_LIST_HPP 1

#include <initializer_list>
#include <utility>

#include <cstddef>

namespace ustl {

template <typename... Types>
struct TypeList {
    static constexpr auto size() -> std::size_t {
        return sizeof...(Types);
    }
};

/// The position of the first condition that is true, their number if none is.
///
/// With a condition for each type of a pack it finds one of them: `Types...[first_true({...})]`.
consteval auto first_true(std::initializer_list<bool> const conditions) -> std::size_t {
    std::size_t index = 0;
    for (auto const condition: conditions) {
        if (condition) {
            break;
        }
        ++index;
    }
    return index;
}

/// The type at |Index|. Where the types are one pack, write `Types...[Index]`; this is for a pack
/// with something after it, such as what to take when `first_true()` found nothing.
template <std::size_t Index, typename... Types>
using TypeAt = Types...[Index];

template <std::size_t... Indices>
using IndexSequence = std::index_sequence<Indices...>;

template <std::size_t Size>
using MakeIndexSequenceT = std::make_index_sequence<Size>;

} // namespace ustl

#endif // USTL_UTIL_TYPE_LIST_HPP
