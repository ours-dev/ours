/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef TESTING_CONTRACT_SYSCALL_CONTRACT_HPP
#define TESTING_CONTRACT_SYSCALL_CONTRACT_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <string_view>

/// Shared behavioral contract executed identically against both:
///   1. //system/lib/testing/fake_kernel on the host, and
///   2. the real kernel vDSO inside a booted dev image.
///
/// Scope boundary: covers only the semantics fake_kernel promises to model
/// (channel FIFO, partial-buffer reporting, PeerClosed drain & handle
/// consumption, one-shot level-triggered object_wait_async, cancel-on-close,
/// port packet FIFO, uandle_close invalid/double-close, a VMO's zeros and
/// bounds, and debug_write max length). Rights enforcement and cross-table handle transfer remain outside
/// fake_kernel's contract and are verified separately in routing_checks.
namespace contract {

struct Summary final {
    u32 passed = 0;
    u32 failed = 0;
};

struct Reporter final {
    void *ctx = nullptr;
    auto (*on_fail)(void *ctx, std::string_view test_name, std::string_view detail)
        -> void = nullptr;
    auto (*on_status_mismatch)(void *ctx, std::string_view test_name, std::string_view step,
                               ours::Status got, ours::Status expected) -> void = nullptr;
};

[[nodiscard]]
auto run_all(Reporter const &reporter) -> Summary;

} // namespace contract

#endif // #ifndef TESTING_CONTRACT_SYSCALL_CONTRACT_HPP
