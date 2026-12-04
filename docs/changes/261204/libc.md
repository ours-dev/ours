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
