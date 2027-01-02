/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#include <ustl/util/type_list.hpp>
#include <ustl/util/type_map.hpp>

#include <concepts>

namespace {
using ustl::TypeAlgos;
using ustl::TypeList;
using ustl::TypeMap;
using ustl::TypeMapEntry;

// The key `long` has two entries: the first one counts.
using Names = TypeMap<TypeMapEntry<int, char>, TypeMapEntry<long, short>, TypeMapEntry<long, bool>>;

static_assert(std::same_as<TypeAlgos::Find<Names, int>, char>);
static_assert(std::same_as<TypeAlgos::Find<Names, long>, short>);
static_assert(std::same_as<TypeAlgos::Find<Names, char>, TypeAlgos::NotFound>);
static_assert(std::same_as<TypeAlgos::Find<TypeMap<>, int>, TypeAlgos::NotFound>);

template <typename T>
using IsInt = std::is_same<T, int>;

// A matching type is dropped, and the others keep their order.
static_assert(std::same_as<TypeAlgos::Filter<TypeList<int, char, int, long, char>, IsInt>,
                           TypeList<char, long, char>>);
static_assert(std::same_as<TypeAlgos::Filter<TypeList<char, long>, IsInt>, TypeList<char, long>>);
static_assert(std::same_as<TypeAlgos::Filter<TypeList<int, int>, IsInt>, TypeList<>>);
static_assert(std::same_as<TypeAlgos::Filter<TypeList<>, IsInt>, TypeList<>>);
} // namespace

auto main() -> int {
    return 0;
}
