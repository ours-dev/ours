/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <kconcurrent/chain_lock_transaction.hpp>

#include <ours/mm/cpu_local.hpp>

namespace kconcurrent {
namespace {
    /// Each CPU's active transaction. Written and read with interrupts off, by its own CPU only.
    CPU_LOCAL
    ChainLockTransaction *CURRENT_TRANSACTION;
} // namespace

auto ChainLockTransaction::active() -> ChainLockTransaction * {
    return ours::mm::CpuLocal::access(CURRENT_TRANSACTION);
}

auto ChainLockTransaction::set_active(ChainLockTransaction *const transaction) -> void {
    ours::mm::CpuLocal::access(CURRENT_TRANSACTION) = transaction;
}

} // namespace kconcurrent
