/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef USTL_TRAITS_CONST_LIKE_HPP
#define USTL_TRAITS_CONST_LIKE_HPP 1

#include <type_traits>

namespace ustl::traits {

/// |T|, const when the object |Self| names is. For the return type of a function written once for
/// both: `auto find(this auto &self, Key key) -> ConstLike<decltype(self), Entry> *`.
template <typename Self, typename T>
using ConstLike = std::conditional_t<std::is_const_v<std::remove_reference_t<Self>>, T const, T>;

} // namespace ustl::traits

#endif // USTL_TRAITS_CONST_LIKE_HPP
