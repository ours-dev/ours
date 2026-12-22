/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_GROUP_HPP
#define COUNTERS_GROUP_HPP 1

#include <ours/types.hpp>

#include <string_view>

namespace counters {
/// The most bytes a counter's name has: a descriptor's name field less the NUL that ends it.
inline constexpr auto MAX_NAME_BYTES = usize{60};

/// The name of the file, in each directory of the counters, that reads the whole group the directory
/// is. No counter's name begins with a dot, so it is no counter's.
inline constexpr auto GROUP_FILE = std::string_view{".group"};
} // namespace counters

#endif // #ifndef COUNTERS_GROUP_HPP
