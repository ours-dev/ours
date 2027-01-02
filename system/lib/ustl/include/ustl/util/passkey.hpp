/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Zero-cost C++26 passkey restricting a public member function to named owner types without
/// opening the rest of a class via `friend`.
#ifndef USTL_UTIL_PASSKEY_HPP
#define USTL_UTIL_PASSKEY_HPP 1

namespace ustl::util {

template <typename... Owners>
class Key final {
  private:
    friend Owners...;

    // User-provided rather than defaulted so Key is not an aggregate and outsiders cannot form {}.
    constexpr Key() noexcept {}
};

} // namespace ustl::util

#endif // USTL_UTIL_PASSKEY_HPP
