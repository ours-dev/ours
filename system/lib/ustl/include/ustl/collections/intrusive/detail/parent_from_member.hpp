/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef USTL_COLLECTIONS_INTRUSIVE_DETAIL_PARENT_FROM_MEMBER_HPP
#define USTL_COLLECTIONS_INTRUSIVE_DETAIL_PARENT_FROM_MEMBER_HPP 1

#include <ustl/mem/container_of.hpp>

#include <cstddef>

namespace ustl::collections::intrusive::detail {
template <typename Parent, typename Member>
[[nodiscard]]
inline auto member_offset(Member Parent::*const ptr) noexcept -> std::ptrdiff_t {
    return ustl::mem::offset_of(ptr);
}

template <typename Parent, typename Member>
[[nodiscard]]
inline auto parent_from_member(Member *const member, Member Parent::*const ptr) noexcept
    -> Parent * {
    return ustl::mem::container_of(member, ptr);
}

template <typename Parent, typename Member>
[[nodiscard]]
inline auto parent_from_member(Member const *const member, Member Parent::*const ptr) noexcept
    -> Parent const * {
    return ustl::mem::container_of(member, ptr);
}
} // namespace ustl::collections::intrusive::detail

#endif // USTL_COLLECTIONS_INTRUSIVE_DETAIL_PARENT_FROM_MEMBER_HPP
