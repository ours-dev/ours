/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_COMMON_TEST_GUEST_CHECKS_HPP
#define APP_COMMON_TEST_GUEST_CHECKS_HPP 1

#include <ours/types.hpp>

namespace app::tests {
/// Checks what of //system/app/common a host cannot run -- memory, threads -- and its file calls
/// against real servers, and prints "app: library checks passed" or lines with "FAILED".
///
/// Behavior: |vma| is this process's root region. The files are made and removed below /vfs/tmp;
/// without |has_namespace| there are none to reach, and that part is skipped.
auto check_library(ours::Uandle vma, bool has_namespace) -> void;
} // namespace app::tests

#endif // #ifndef APP_COMMON_TEST_GUEST_CHECKS_HPP
