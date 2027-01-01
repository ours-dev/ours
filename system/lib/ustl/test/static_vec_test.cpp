/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#include <ustl/collections/error.hpp>
#include <ustl/collections/static_vec.hpp>

#include <algorithm>
#include <array>
#include <memory>

#include <cassert>
#include <cstddef>

namespace {
using Values = ustl::collections::StaticVec<int, 64>;

// Made by the compiler, as the kernel's static ones are.
constinit Values CONSTANT;

// A new vector writes its size, not the room for its elements.
auto making_one_writes_no_element() -> bool {
    constexpr auto MARK = std::byte{0xA5};
    alignas(Values) std::array<std::byte, sizeof(Values)> memory;
    memory.fill(MARK);
    auto *const made = std::construct_at(reinterpret_cast<Values *>(memory.data()));
    // Laundered: the compiler may not assume what the bytes of the elements are.
    auto const *const bytes = std::launder(memory.data());
    asm volatile("" : : "r"(bytes) : "memory");
    auto const is_untouched =
        std::all_of(bytes, bytes + (64 * sizeof(int)), [&](auto byte) { return byte == MARK; });
    std::destroy_at(made);
    return is_untouched;
}
} // namespace

auto main() -> int {
    assert(CONSTANT.empty());
    assert(making_one_writes_no_element());

    ustl::collections::StaticVec<int, 2> values{};
    assert(values.empty());
    assert(values.front().is_none());

    assert(values.push_back(2).is_ok());
    assert(values.push_back(4).is_ok());
    assert(values.size() == 2U);
    assert(values.front().value() == 2);
    assert(values.back().value() == 4);
    assert(values.at(2).is_none());

    const auto overflow = values.push_back(6);
    assert(overflow.is_err());
    assert(overflow.error() == ustl::collections::Error::CapacityOverflow);
    assert(values.size() == 2U);

    const auto removed = values.pop_back();
    assert(removed.is_some());
    assert(removed.value() == 4);
    assert(values.back().value() == 2);
}
