/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef USTL_MEM_CONTAINER_OF_HPP
#define USTL_MEM_CONTAINER_OF_HPP 1

#include <new>

#include <cstddef>
#include <cstdint>

namespace ustl::mem {

template <typename Container, typename Member>
[[nodiscard]]
inline auto offset_of(Member Container::*const member) noexcept -> std::ptrdiff_t {
    // ABI-level pointer-to-member offset recovery for standard and non-standard layout structs.
    auto const *const owner = static_cast<Container const *>(nullptr);
    auto const *const field =
        static_cast<char const *>(static_cast<void const *>(&(owner->*member)));
    auto const *const base = static_cast<char const *>(static_cast<void const *>(owner));
    return field - base;
}

template <typename Container, typename Member>
[[nodiscard]]
inline auto container_of(Member *const member, Member Container::*const field) noexcept
    -> Container * {
    auto const address =
        reinterpret_cast<std::uintptr_t>(member) - static_cast<std::uintptr_t>(offset_of(field));
    return std::launder(reinterpret_cast<Container *>(address));
}

template <typename Container, typename Member>
[[nodiscard]]
inline auto container_of(Member const *const member, Member Container::*const field) noexcept
    -> Container const * {
    auto const address =
        reinterpret_cast<std::uintptr_t>(member) - static_cast<std::uintptr_t>(offset_of(field));
    return std::launder(reinterpret_cast<Container const *>(address));
}

} // namespace ustl::mem

#endif // USTL_MEM_CONTAINER_OF_HPP
