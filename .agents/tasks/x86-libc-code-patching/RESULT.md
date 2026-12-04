# x86-libc-code-patching: boot-patched x86 string routines and word-wide generic libc

**Date**: 2026-12-04

## Delivered

1. **Word-wide generic `ours::libc` string routines** (`e114dc63`): Replaced the single-byte loops in `system/lib/libc/src/string_impl.cpp` (`memcpy`, `memmove`, `memset`) with 8-byte aligned destination stores, 32-byte unrolled loops, unaligned word source loads, and an overlap-safe high-to-low `copy_backward()` routine, plus expanded `system/lib/libc/test/string_test.cpp` (`96`-byte exhaustive `memmove` overlap matrix).
2. **`physboot` kernel code-patching pipeline** (`2587c816`): Added `Erms` (`CPUID.7:EBX[9]`) and `Fsrm` (`CPUID.7:EDX[4]`) feature bits in `kernel/arch/x86/lib/arch/include/arch/x86/processor/feature.hpp`, packaged hermetic `.bin` alternatives into `<image>/code-patch-alternatives` via `kernel/lib/code_patching/pack_alternatives.py` and `kernel_elf_image.gni`, added `load_bias` handling to `code_patching::apply_code_patches()`, and wired `apply_kernel_code_patches()` in `kernel/phys/physboot.cpp` before `build_kernel_aspace()` seals RX kernel text mappings.
3. **Boot-patched x86 strong `memcpy`, `memmove`, and `memset` overrides** (this commit): Added `kernel/arch/x86/kernel/string.S` with `< 32B` overlapping register fast paths and `.code_patch_start`/`.code_patch_end` sites (`x86_memcpy_large` and `x86_memset_large`) defaulting to `rep movsq`/`rep stosq` + 8-byte tail store and patched at boot to `kernel/arch/x86/kernel/memcpy_erms_alt.S` (`rep movsb`) and `kernel/arch/x86/kernel/memset_erms_alt.S` (`rep stosb`) when `CPUID` advertises `ERMS`; added `kernel/tests/string_patch_test.cpp` (`StringPatch.*`); cleared `docs/repairs/261005/libc.md`; and recorded raw CSV samples and statistics in `docs/perf/261204/libc-string.md`.

## Verification

- **Static checks**:
  - `python3 scripts/format_cpp.py --check`, `python3 scripts/format_gn.py --check`, and `python3 scripts/lint_docs.py --changed`: 0 issues across all 3 commits.
  - `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'`: 0 diagnostics across `phys`, `dbg.0`, `dbg.1`, `user-x86`, and `host`.
- **Boot and test checks (`boot_check.py` + `kshell_run.py`)**:
  - Default `CPU=Nehalem` (no ERMS):
    - Serial log: `[info] physboot: applied 0 of 2 code patch(es)`.
    - `boot_check.py`: `dbg PASS (5.9s, 46 passed, 0 failed)`, `rel PASS (4.9s, 44 passed, 0 failed)`, `host-tests PASS (186 passed, 0 failed)`.
    - `kshell_run.py`: `ktest sel=StringPatch.*` -> `ran=3 passed=3 failed=0`.
  - `CPU=Haswell` (with ERMS):
    - Serial log: `[info] physboot: applied 2 of 2 code patch(es)`.
    - `CPU=Haswell boot_check.py`: `dbg PASS (6.4s, 46 passed, 0 failed)`, `rel PASS (5.8s, 44 passed, 0 failed)`, `host-tests PASS (186 passed, 0 failed)`.
    - `CPU=Haswell kshell_run.py`: `ktest sel=StringPatch.*` -> `ran=3 passed=3 failed=0`.
- **Performance measurements (`25` samples at `log verb=level level=info`, `docs/perf/261204/libc-string.md`)**:
  - Stage 1 (`e114dc63`, portable 8-byte words) vs baseline (`3019ad67`): `read-resident-256` `3,326 us` -> `510 us` (`6.52x`), `write-resident-256` `3,333 us` -> `499 us` (`6.68x`), `local-cow-remap-64` `20,718` -> `7,640 ns/fault` (`2.71x`), `vma-map-anywhere-16` `9,500` -> `4,718 ns/pair` (`2.01x`).
  - Stage 2a (`CPU=Nehalem`, unpatched `rep movsq`/`rep stosq`) vs baseline: `read-resident-256` `3,326 us` -> `603 us` (`5.52x`), `write-resident-256` `3,333 us` -> `594 us` (`5.61x`), `local-cow-remap-64` `20,718` -> `8,281 ns/fault` (`2.50x`), `vma-map-anywhere-16` `9,500` -> `4,843 ns/pair` (`1.96x`).
  - Stage 2b (`CPU=Haswell` under QEMU TCG): `physboot` patched both sites to `rep movsb`/`rep stosb`; bare-metal ERMS throughput is not measured (QEMU TCG emulates `rep movsb` as a 1-byte loop; documented in `docs/perf/261204/libc-string.md`).

## Deviations from the design

- Verified ERMS boot patching with `CPU=Haswell` rather than `CPU=max` because `boot_check.py` runs under QEMU TCG on macOS where `Haswell` cleanly enables `CPUID.7:EBX[9]` (`ERMS`) without unsupported host-passthrough features.

## Found along the way

- **Fixed in passing (`kernel/lib/code_patching/include/lib/code_patching/asm.hpp`)**: `.code_patch_end` previously used `.ifgt CODE_PATCH_MAX_<case> - (_cps_end_<name> - <name>)`, which fails in LLVM's integrated assembler whenever real instructions sit inside the patch block because label differences across instructions are resolved at layout time (Pass 2) rather than parse time (Pass 1). Replaced `.ifgt` with a layout-time `.skip` expression using GAS relational truth values (`>` evaluates to `-1` when true and `0` when false).
- **Fixed in passing (`kernel/arch/x86/lib/arch/include/arch/x86/code_patches.hpp`)**: Wrapped `.set CASE_ID_*` directives in `// clang-format off` and avoided `#define CASE_ID_*` in assembly mode so `.ifndef CASE_ID_*` in generated `case_sizes.inc` tests assembler symbols rather than integer literals.
- **Unfixed findings already tracked in `docs/repairs/`**:
  - SMP TLB shootdown lacks a full-flush page-count ceiling and `VmMapping::remap_locked()` issues a redundant unmap IPI per COW fault (`docs/repairs/261002/x86-mm.md`, item 3).
  - `alloc_frames_contiguous()` zeroes the entire `2^order` buddy block and frees `2^order - n` surplus frames one by one (`docs/repairs/261031/mm.md`, item 1).
  - `PageQueues::take_accessed()` harvests PTE Accessed bits and flushes TLBs even for non-reclaimable anonymous pages (`docs/repairs/261030/mm.md`, item 2).

## Not done

- Bare-metal hardware benchmark of ERMS `rep movsb`/`rep stosb` (`machine: emulated` under QEMU TCG); recorded in `docs/perf/261204/libc-string.md`.
- RISC-V `physboot` alternative selection (`kernel/arch/riscv/phys/` has no code-patch cases yet; generic 8-byte word routines in `system/lib/libc/src/string_impl.cpp` cover RISC-V).
