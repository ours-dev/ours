/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SORT_RUN_HPP
#define SORT_RUN_HPP 1

#include <ours/types.hpp>

#include "order.hpp"
#include "request.hpp"
#include <app/stream.hpp>
#include <ustl/option.hpp>

namespace sort {
/// How a run went.
struct Outcome {
    /// The bytes read.
    u64 bytes = 0;

    /// The lines read, and how many of them are left to write: fewer with Rules::unique.
    usize lines = 0;
    usize kept = 0;

    /// The most threads that worked at once.
    usize threads = 1;

    /// What ended the run early.
    ustl::Option<app::Failure> failure = ustl::NONE;
};

/// Sorts the lines of |request.input| into |request.output| or onto the console, with |vma| being
/// this process's root region (HandleType::VmaRoot).
///
/// Behavior: the file is read whole, at most |max_size| bytes of it, and sorted in memory, and only
/// then is the output opened, which empties it. So the two may be the same, and a file that cannot
/// be read costs the output nothing. Every line written ends in a '\n'. On the console, a line is
/// cut after 1024 bytes, and one a terminal would obey is counted instead.
///
/// Pre:
///   - |max_size| is at most Order::MAX_TEXT.
[[nodiscard]]
auto run(Request const &request, usize max_size, ours::Uandle vma) -> Outcome;
} // namespace sort

#endif // #ifndef SORT_RUN_HPP
