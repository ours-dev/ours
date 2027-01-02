/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#include <ustl/io/direct_memory.hpp>

#include <array>
#include <concepts>
#include <utility>

#include <cassert>

namespace {
using ustl::io::DirectMemory;
using ustl::views::Span;

// A const memory must not hand out a word to write, though the span it holds would let it.
template <typename Memory, typename Word>
constexpr auto READS_AS =
    std::same_as<decltype(std::declval<Memory &>().template read_at<u32>(0)), Word *> &&
    std::same_as<decltype(std::declval<Memory &>().template read_at_n<u32>(0, 1)), Span<Word>> &&
    std::same_as<decltype(std::declval<Memory &>().template read_and_cast<u32>(0, 4)), Span<Word>>;
static_assert(READS_AS<DirectMemory, u32>);
static_assert(READS_AS<DirectMemory const, u32 const>);

template <typename Memory>
auto check_reads() -> void {
    std::array<u32, 4> words{10, 11, 12, 13};
    Memory memory{words.data(), sizeof(words)};

    assert(memory.template read_at<u32>(4) == &words[1]);
    auto const two = memory.template read_at_n<u32>(8, 2);
    assert(two.size() == 2 && two.data() == &words[2]);
    auto const all = memory.template read_and_cast<u32>(0, sizeof(words));
    assert(all.size() == 4 && all.data() == words.data());

    // Past the end, off its alignment, a size that overflows, and half a word.
    assert(memory.template read_at<u32>(16) == nullptr);
    assert(memory.template read_at<u32>(2) == nullptr);
    assert(memory.template read_at_n<u32>(8, 3).size() == 0);
    assert(memory.template read_at_n<u32>(1, 1).size() == 0);
    assert(memory.template read_at_n<u32>(0, ~usize{0}).size() == 0);
    assert(memory.template read_and_cast<u32>(0, 6).size() == 0);
}
} // namespace

auto main() -> int {
    check_reads<DirectMemory>();
    check_reads<DirectMemory const>();
}
