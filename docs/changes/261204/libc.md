# libc changes

## Widen generic memcpy, memmove, and memset to 8-byte words (2026-12-04)

**Files**
- `system/lib/libc/src/string_impl.cpp` — replace byte-at-a-time loops in `ours::libc::memcpy`, `memmove`, and `memset` with 8-byte aligned destination stores, 32-byte unrolled inner loops, and overlap-safe backward word copies
- `system/lib/libc/test/string_test.cpp` — add unaligned multi-word length checks for `memcpy`/`memset` and widen the exhaustive `memmove` overlap matrix from `32` bytes to `96` bytes
- `.agents/tasks/x86-libc-code-patching/PLAN.md` — record the three-step plan for generic word-wide `libc`, `physboot` code-patching wiring, and x86 boot-patched `memcpy`/`memset`

**Symptom**
`vmoio.bench` measured `3,326 us` (`~13.0 us/page`) for `vmo->read()` of `1 MiB` (`256` already-committed pages), slower than allocating and zero-filling `4 MiB` (`2,683 us`) in `commit_range()`, and `local-cow-remap-64` spent `~13 us` (`~63%`) of each `20.7 us` local copy-on-write write fault inside `std::memcpy(..., PAGE_SIZE)`.

**Cause**
Every target toolchain compiles with `-ffreestanding` (implying `-fno-builtin`), and `system/lib/libc/src/string_impl.cpp` explicitly compiles with `-fno-builtin` (plus `-mno-sse` in the kernel). Every runtime-sized `std::memcpy`, `std::memmove`, and `std::memset` across `phys`, the kernel, and user programs fell back to `ours::libc`'s single-byte loops (`4,096` byte loads, stores, and loop branches per `4 KiB` page).

**Change**
Replaced the single-byte loops in `ours::libc::memcpy`, `memmove`, and `memset` with portable 8-byte word-wide routines using `may_alias` word stores after aligning the destination pointer, `4 x 8`-byte (`32`-byte) unrolled loops, `packed, may_alias` unaligned source loads when source and destination differ modulo `8`, and an overlap-safe high-to-low `copy_backward()` that loads all four source words into registers before storing when `dst` lies strictly inside `(src, src + n)`:

```cpp
// system/lib/libc/src/string_impl.cpp
// Before:
for (usize i = 0; i < n; ++i) {
    d[i] = s[i];
}

// After:
while (n >= 4 * WORD_BYTES) {
    auto *const dw = reinterpret_cast<Word *>(d);
    auto const *const sw = reinterpret_cast<Word const *>(s);
    auto const w0 = sw[0];
    auto const w1 = sw[1];
    auto const w2 = sw[2];
    auto const w3 = sw[3];
    dw[0] = w0;
    dw[1] = w1;
    dw[2] = w2;
    dw[3] = w3;
    d += 4 * WORD_BYTES;
    s += 4 * WORD_BYTES;
    n -= 4 * WORD_BYTES;
}
```

Keeping this generic implementation in `system/lib/libc` speeds up `phys`, user programs, RISC-V builds, and host unit tests while preserving `WEAK_LINK` in `string.cpp` for architecture-specific strong overrides.

**Reference**
Musl `src/string/memcpy.c` and `src/string/memset.c` portable word-at-a-time fallback; Zircon `zircon/kernel/lib/libc/string/` generic C fallbacks behind weak symbols.

**Verification**
- `python3 scripts/format_cpp.py --check` on `string_impl.cpp` and `string_test.cpp`, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'` across all 5 compiled toolchains (`phys`, `dbg.0`, `dbg.1`, `user-x86`, `host`), and `python3 scripts/lint_docs.py --changed`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (5.5s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (4.7s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 5.0s, including the 96-byte exhaustive memmove overlap matrix)`
- Stage 1 benchmark vs baseline (`25` samples at `log verb=level level=info`, `scripts/perf_stats.py --compare`):
  - `read-resident-256`: `3,326,000 ns` -> `510,000 ns` (**`6.52x`**, `-84.7%`)
  - `write-resident-256`: `3,333,000 ns` -> `499,000 ns` (**`6.68x`**, `-85.0%`)
  - `read-reclaimable-256`: `3,356,000 ns` -> `517,000 ns` (**`6.49x`**, `-84.6%`)
  - `smp-read-resident-256`: `927,250 ns` -> `162,062 ns` (**`5.72x`**, `-82.5%`)
  - `local-cow-remap-64`: `20,718 ns/fault` -> `7,640 ns/fault` (**`2.71x`**, `-63.1%`)
  - `vma-map-anywhere-16`: `9,500 ns/pair` -> `4,718 ns/pair` (**`2.01x`**, `-50.3%`)

**Deliberately not done**
Did not use SSE/AVX vector registers (forbidden in kernel mode by `-mno-sse`), and kept x86 `rep movsq`/`rep movsb` boot-time code patching for the dedicated `physboot` + `kernel/arch/x86` commits that follow.

**How it was found**
`vmoio.bench` (`3019ad67`) showed `1 MiB` resident `vmo->read()` taking `3.33 ms` against `2.68 ms` for `4 MiB` `commit_range()`, leading directly to `system/lib/libc/src/string_impl.cpp`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `copy_backward()` load all four `8`-byte words (`w3..w0`) into local registers before writing any of `dw[3..0]` when `dst` is `1..31` bytes above `src`?
2. Why does `system/lib/libc` still need a fast portable implementation even when `kernel/arch/x86` provides boot-patched strong `memcpy` and `memset` symbols?
3. Why is `string_impl.cpp` compiled with `-fno-builtin` in every toolchain, including the host test toolchain?

## Add boot-patched x86 strong overrides for memcpy, memmove, and memset (2026-12-04)

**Files**
- `kernel/arch/x86/kernel/string.S` — add strong x86-64 `memcpy`, `memmove`, and `memset` implementations with `< 32B` overlapping register fast paths and `.code_patch_start`/`.code_patch_end` sites `x86_memcpy_large` and `x86_memset_large`
- `kernel/arch/x86/kernel/memcpy_erms_alt.S` — add hermetic ERMS `rep movsb` alternative (`X86_MEMCPY_ERMS`, case `1`)
- `kernel/arch/x86/kernel/memset_erms_alt.S` — add hermetic ERMS `rep stosb` alternative (`X86_MEMSET_ERMS`, case `2`)
- `kernel/arch/x86/kernel/BUILD.gn` — compile hermetic ERMS alternatives, generate `case_sizes.inc`, and link `string.S` into `//kernel/arch/x86/kernel`
- `kernel/arch/x86/lib/arch/include/arch/x86/code_patches.hpp` — define `CASE_ID_X86_MEMCPY_ERMS` and `CASE_ID_X86_MEMSET_ERMS` with GAS `.set` symbols in `__ASSEMBLER__` mode so `.ifndef CASE_ID_*` in generated `case_sizes.inc` sees symbol identifiers
- `kernel/lib/code_patching/include/lib/code_patching/asm.hpp` — replace parse-time `.ifgt` in `.code_patch_end` with a layout-time `.skip` expression so LLVM's integrated assembler resolves instruction-spanning patch blocks
- `kernel/tests/string_patch_test.cpp` — add `StringPatch.*` kernel tests exercising runtime `memcpy`, `memset`, and `memmove` through `volatile` function pointers across alignments, overlaps, and multi-page buffers
- `kernel/tests/BUILD.gn` — register `kernel_test("string_patch")` in `//kernel/tests`
- `docs/repairs/261005/libc.md` — clear resolved kernel `memset`/`memcpy` repair item
- `docs/perf/261204/libc-string.md` — record baseline, Stage 1, and Stage 2 (`CPU=Nehalem` vs `CPU=Haswell`) measurements and raw CSV sample sets
- `.agents/tasks/x86-libc-code-patching/RESULT.md` — record delivered commits, verification, and findings

**Symptom**
Even with a portable C++ word loop in `system/lib/libc`, `string.cpp` exposes `memcpy`, `memmove`, and `memset` as `WEAK_LINK` hooks specifically so architectures can supply optimal non-SSE kernel assembly (`docs/repairs/261005/libc.md`, item 1), and assembling a real instruction sequence inside `.code_patch_start`/`.code_patch_end` failed with `error: expected absolute expression` on `.ifgt CODE_PATCH_MAX_<case> - (_cps_end_<name> - <name>)`.

**Cause**
1. No x86 strong overrides existed in `kernel/arch/x86/`, leaving `vmours` without hardware string instructions (`rep movsq`/`rep stosq` on pre-ERMS cores, `rep movsb`/`rep stosb` on ERMS cores) or branch-light overlapping register transfers for `< 32`-byte buffers where `rep` microcode startup (`~15`–`35` cycles) dominates.
2. In LLVM's integrated assembler, `.ifgt` is evaluated during Pass 1 (parse time), before instruction relaxation determines the byte distance `_cps_end_<name> - <name>` across variable-length x86 instructions. Any `.code_patch_start`/`.code_patch_end` block containing real instructions therefore failed at parse time when `CODE_PATCH_MAX_<case>` was defined.

**Change**
1. Added `kernel/arch/x86/kernel/string.S` overriding `memcpy`, `memmove`, and `memset` inside `vmours`:
   - Lengths `< 32` bytes execute overlapping `1`/`2`/`4`/`8`/`16`-byte register loads and stores (`0`, `1`, `2..3`, `4..7`, `8..15`, `16..31`) without `rep` startup overhead.
   - Lengths `>= 32` bytes default to `rep movsq` / `rep stosq` for `n / 8` quadwords plus one overlapping 8-byte store of the final `[n - 8, n)` tail (saving the last `8` source bytes into `%r8` before `rep movsq` in `memcpy`/forward `memmove` so forward-overlapping `memmove` with `dst < src` never clobbers its own tail), and are patched in place by `physboot` to `rep movsb` / `rep stosb` when `CPUID.7:EBX[9]` (`ERMS`) is set:

```gas
// kernel/arch/x86/kernel/string.S
.code_patch_start x86_memcpy_large
    movq -8(%rsi, %rdx), %r8
    movq %rdx, %rcx
    shrq $3, %rcx
    rep movsq
    movq %r8, -8(%rax, %rdx)
    ret
.code_patch_end x86_memcpy_large, X86_MEMCPY_ERMS
```

2. Fixed `.code_patch_end` in `kernel/lib/code_patching/include/lib/code_patching/asm.hpp` to defer padding calculation to Pass 2 layout time via `.skip`:

```gas
// Before:
.ifdef CODE_PATCH_MAX_\case_suffix
    .ifgt CODE_PATCH_MAX_\case_suffix - (_cps_end_\name - \name)
        .skip CODE_PATCH_MAX_\case_suffix - (_cps_end_\name - \name), 0x90
    .endif
.endif

// After (in GAS expressions, `>` evaluates to -1 when true and 0 when false):
.ifdef CODE_PATCH_MAX_\case_suffix
    .skip -(((CODE_PATCH_MAX_\case_suffix) - (_cps_end_\name - \name)) * (((CODE_PATCH_MAX_\case_suffix) - (_cps_end_\name - \name)) > 0)), 0x90
.endif
```

**Reference**
Zircon `zircon/kernel/lib/libc/string/arch/x86/memcpy.S` and `memset.S` (`CODE_PATCH_FUNC` switching between `movsq`/`stosq` and `movsb`/`stosb` on `X86_FEATURE_ERMS`); Linux `arch/x86/lib/memcpy_64.S` (`__memcpy` `< 32B` overlapping register fast path + `ALTERNATIVE` for `X86_FEATURE_ERMS`).

**Verification**
- `python3 scripts/format_cpp.py --check`, `python3 scripts/format_gn.py --check`, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' kernel/tests/string_patch_test.cpp`, and `python3 scripts/lint_docs.py --changed`: 0 diagnostics.
- Default `CPU=Nehalem` (no ERMS):
  - Serial log: `[info] physboot: applied 0 of 2 code patch(es)`.
  - `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.9s)`, `rel PASS (4.9s)`, `host-tests PASS (186 passed, 0 failed)`.
  - `kshell_run.py`: `ktest sel=StringPatch.*` -> `ran=3 passed=3 failed=0`.
- `CPU=Haswell` (with ERMS):
  - Serial log: `[info] physboot: applied 2 of 2 code patch(es)`.
  - `CPU=Haswell python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (6.4s)`, `rel PASS (5.8s)`, `host-tests PASS (186 passed, 0 failed)`.
  - `CPU=Haswell kshell_run.py`: `ktest sel=StringPatch.*` -> `ran=3 passed=3 failed=0`.
- `docs/perf/261204/libc-string.md` (`25` samples at `log verb=level level=info`): on default `CPU=Nehalem`, `read-resident-256` improved `3,326 us` -> `603 us` (**`5.52x`**), `write-resident-256` `3,333 us` -> `594 us` (**`5.61x`**), `local-cow-remap-64` `20,718` -> `8,281 ns/fault` (**`2.50x`**), and `vma-map-anywhere-16` `9,500` -> `4,843 ns/pair` (**`1.96x`**).

**Deliberately not done**
Did not patch `< 32`-byte transfers to `rep movsb` via `FSRM` (`CPUID.7:EDX[4]`): `2`–`4` overlapping register loads and stores have no microcode setup latency on any x86-64 core and share the tail path of backward `memmove`. Bare-metal ERMS throughput remains unmeasured under QEMU TCG (`machine: emulated`).

**How it was found**
`docs/repairs/261005/libc.md` item 1 and `vmoio.bench`/`tlbshootdown.bench` (`3019ad67`); the `.ifgt` parse-time error surfaced immediately upon assembling `x86_memcpy_large` with `case_sizes.inc`.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `x86_memcpy_large` load `-8(%rsi, %rdx)` into `%r8` *before* executing `rep movsq` when `memmove` jumps to `x86_memcpy_large` for a forward-overlapping copy (`dst < src` and `dst + n > src`)?
2. Why does `.ifgt CODE_PATCH_MAX - (_cps_end - _cps_start)` fail in LLVM's integrated assembler across x86 instructions while `.skip` with the same label difference succeeds?
3. Why does enabling `CPU=Haswell` under QEMU TCG make `4 KiB` `memcpy` ~6.6x slower than `CPU=Nehalem`, whereas real Haswell hardware makes it faster?
