/// Copyright 2026 The Ours Authors
///
/// Use of this source code is governed by a MIT-style
/// license that can be found in the LICENSE file or at
/// https://opensource.org/licenses/MIT

#ifdef __ASM__
.cfi_sections.debug_frame
#else
// Use a pragma to set all objects to hidden, the command-line option does t
// apply to __extern__s.
#pragma GCC visibility push(hidden)
#if !defined(__clang__)
// With GCC, -fno-asynchronous-unwind-tables -fno-unwind-tables emits only a partial .debug_frame
// and no `.cfi_sections` of its own, so inject one early here (kernel/debug_frame.S does the same
// for assembly).
__asm__(".cfi_sections .debug_frame");
#endif
#endif