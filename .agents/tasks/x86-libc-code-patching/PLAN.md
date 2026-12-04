# x86-libc-code-patching: boot-patched x86 string routines and word-wide generic libc

**Date**: 2026-12-04
**Status**: Accepted

## Request
Eliminate the byte-at-a-time `memcpy`, `memmove`, and `memset` bottleneck uncovered by `vmoio.bench` and `tlbshootdown.bench` using the repository's boot-time `code_patching` facility (Option 1): upgrade generic `ours::libc` routines for `phys`, userspace, RISC-V, and host tests; wire `physboot` to apply `.code-patches` metadata at boot; and provide x86 kernel strong overrides patched at boot between `rep movsq`/`rep stosq` and ERMS `rep movsb`/`rep stosb`.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Kernel x86 `memcpy`/`memset` dispatch | (1) Boot-time `code_patching` wired through `physboot` + word-wide generic `libc`; (2) Static `rep movsq`/`stosq` without touching `physboot` | Option 1 | None | Option 1 (2026-12-04) |

## Steps
1. Widen generic `ours::libc::memcpy`, `memmove`, and `memset` in `system/lib/libc/src/string_impl.cpp` to 8-byte aligned stores (with 32-byte unrolling and overlap-safe backward word copies), expand `system/lib/libc/test/string_test.cpp`, verify with `boot_check.py`, measure Stage 1 with `vmoio.bench` and `tlbshootdown.bench`, and commit.
2. Add x86 `Erms`/`Fsrm` CPUID feature bits, package hermetic code-patch alternatives into `<kernel>/code-patch-alternatives` alongside `<kernel>/code-patches`, wire `physboot` to invoke `code_patching::apply_code_patches()` on the loaded kernel image before `build_kernel_aspace()`, verify with `boot_check.py`, and commit.
3. Add x86 kernel strong `memcpy`, `memset`, and `memmove` overrides in `kernel/arch/x86/` with `< 32B` register fast paths and `.code_patch_start`/`.code_patch_end` sites patched to `rep movsb`/`rep stosb` on CPUs advertising `ERMS`, add kernel unit tests, clear `docs/repairs/261005/libc.md`, record `docs/perf/261204/libc-string.md` across both CPU modes, verify, and commit.

## Files
- `.agents/tasks/x86-libc-code-patching/PLAN.md` — task plan and step breakdown
- `.agents/tasks/x86-libc-code-patching/RESULT.md` — final delivery summary and measurements
- `system/lib/libc/src/string_impl.cpp` — 8-byte word-wide generic `memcpy`, `memmove`, and `memset`
- `system/lib/libc/test/string_test.cpp` — exhaustive alignment, tail, and large-overlap tests
- `kernel/arch/x86/lib/arch/include/arch/x86/processor/feature.hpp` — `Erms` and `Fsrm` CPUID bits
- `kernel/lib/code_patching/code_patching.gni` — `code_patch_alternatives` packaging template
- `kernel/lib/code_patching/generate_case_sizes.py` — dual assembly/C++ `CASE_ID_*` generation
- `kernel/lib/code_patching/pack_alternatives.py` — pack hermetic blobs for BootFS delivery
- `kernel/lib/code_patching/include/lib/code_patching/code_patching.hpp` — optional `load_bias` parameter
- `kernel/lib/code_patching/code_patching.cc` — apply `load_bias` when resolving patch sites
- `kernel/phys/kernel_elf_image.gni` — package `<image>/code-patch-alternatives` when `has_patches` is set
- `kernel/phys/include/ours/phys/elf_image.hpp` — expose `image_base()` for patch-site bias calculation
- `kernel/phys/include/ours/phys/kernel_package.hpp` — add `CODE_PATCH_ALTERNATIVES` vocabulary constant
- `kernel/phys/include/ours/phys/kernel_package_loader.hpp` — expose `code_patches()` and `code_patch_alternatives()`
- `kernel/phys/kernel_package_loader.cpp` — resolve optional patch metadata files in BootFS
- `kernel/phys/physboot.cpp` — apply code patches to loaded kernel image before establishing RX mappings
- `kernel/arch/x86/phys/code_patching.cpp` — x86 alternative selector (`Erms`) and phys patch hooks
- `kernel/arch/x86/kernel/string.S` — strong x86 `memcpy`, `memset`, and `memmove` with patch sites
- `kernel/arch/x86/kernel/memcpy_erms_alt.S` — hermetic ERMS `rep movsb` alternative
- `kernel/arch/x86/kernel/memset_erms_alt.S` — hermetic ERMS `rep stosb` alternative
- `kernel/tests/string_patch_test.cpp` — kernel `ktest` exercising patched `memcpy`, `memset`, and `memmove`
- `docs/repairs/261005/libc.md` — clear resolved byte-loop repair item
- `docs/changes/261204/libc.md` — change records for generic word-wide `libc` and x86 patched overrides
- `docs/changes/261204/phys.md` — change record for `physboot` code-patching integration
- `docs/perf/261204/libc-string.md` — baseline, Stage 1, and Stage 2 performance report and CSVs

## Test plan
- Host unit tests (`out/mm-oop-review/host/obj/system/lib/libc/test/string`): 100% pass across all alignments and `96`-byte exhaustive overlap matrix.
- Kernel tests (`ktest sel=StringPatch.*`) on both default QEMU CPU (no ERMS) and `CPU=max` (with ERMS): `failed=0`, with boot log confirming `applied 0 of 2` vs `applied 2 of 2` patches.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review`: `dbg PASS`, `rel PASS`, `host-tests PASS`.
- Benchmark comparison (`vmoio.bench` + `tlbshootdown.bench`, 25 samples at `log verb=level level=info`) processed via `scripts/perf_stats.py --compare`.
