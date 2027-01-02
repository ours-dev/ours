/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KERNEL_IRQ_MOD_TEST_ACCESS_HPP
#define KERNEL_IRQ_MOD_TEST_ACCESS_HPP 1

#include <ours/irq/types.hpp>
#include <ours/status.hpp>

#include <ktl/result.hpp>

namespace ours::irq {
/// Synthetically dispatches one interrupt on `id` without issuing controller ACK/EOI.
///
/// Behavior: retains the same IRQ RCU reader scope and line guard as production
/// dispatch.
[[nodiscard]]
auto handle_irq_for_test(VIrqNum id) -> IrqReturn;
[[nodiscard]]
auto is_masked_for_test(VIrqNum id) -> ktl::Result<bool>;
[[nodiscard]]
auto root_source_exists_for_test(HIrqNum source) -> bool;
[[nodiscard]]
auto revoke_line_for_test(VIrqNum id) -> Status;
auto unmark_dying_for_test(VIrqNum id) -> void;
} // namespace ours::irq

#endif // KERNEL_IRQ_MOD_TEST_ACCESS_HPP
