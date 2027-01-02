---
name: test-driven-development
description: Drives C++26 kernel and system development with tests using the red-green-refactor loop. Use when implementing any logic, fixing any bug, or changing any behavior. Use when you need to prove that code works, when a bug report arrives, or when you're about to modify existing functionality. Use when asked to add tests to a function, fix a bug in it or change its behavior, even when the code is pasted inline, the request does not mention tests and the answer looks obvious from reading it. The skill writes the failing test first and changes the function second, never the change alone.
---

# Test-Driven Development

Write a failing test that specifies the contract before writing or modifying
the implementation. For bug fixes, write a test that reproduces the bug first
and watch it fail for the expected reason. A test that passes on the old code
proves nothing.

Skip TDD only for pure documentation changes or formatting/comment edits with
zero behavioral impact.

## Choose the test tier first (`ours` test pyramid)

Always push logic to the cheapest tier that genuinely exercises the contract:

| Tier | Where it runs | When to use | How to run |
|------|---------------|-------------|------------|
| **1. Compile-time proof** | `static_assert` / `consteval` | Layout, offsets, concept satisfaction, `= delete`, padding, table completeness, `is_trivially_copyable_v` | `./ours build` (0 runtime cost) |
| **2. Host unit test (`gtest`)** | Host binary (`//...:test` in `//:default`), supports ASan/TSan/LSan | Pure algorithms, data structures (`ustl`, `eftl`, `sched_domain`, `sched_balance`, `sampler:core`, `obi`, `wire`) | `./ours test //path/to:target` or `./ours test 'Suite.Case'` (`--profile asan`/`tsan`/`lsan`) |
| **3. Kernel test (`KTEST`)** | Inside booted `dbg` QEMU image (`//kernel/lib/ktest`) | Real locks, IRQ/preemption context, page tables, PMM/VMM, scheduler, `ChainLock`, syscalls/dispatchers | `./ours test 'Suite.Case'` or `./ours test ktest --out out/<dir> 'ktest sel=Suite.*'` |
| **4. Multi-topology / boot integration** | Full `dbg` + `rel` QEMU boots (`routing_checks`, PS/2, NUMA, high-mem, UBSan) | End-to-end boot, component routing, disk/filesystem stack, NUMA/SRAT/SLIT, >4 GiB RAM | `./ours test`, `--profile numa`, `--profile high-mem`, `--profile kernel-ubsan` |

**Design for host testability:** separate pure policy/algorithms into a
kernel-header-free `:core` target (`kernel/lib/sampler:core`,
`kernel/lib/sched_balance`, `system/lib/ustl`) so they run in milliseconds
under ASan, TSan, and LSan on the host. Reserve `KTEST` for behavior that
genuinely needs live kernel hardware, locks, or address spaces.

**Registration requirement:** every new `kernel_test` suite MUST be added to
`build/test_scopes.json` so `./ours commit` runs it when the module changes
(`test_scopes.py` enforces this), and every new host test target must be
reachable from `//:default`.

## The Red-Green-Refactor loop

### 1. RED — specify the contract as a failing test

Write the smallest test that exercises the observable contract (return
`ktl::Result`/`Status`, post-state, boundary condition, or compile-time
rejection) — **never** internal implementation steps.

```cpp
// Host or KTEST example: test the contract, not private steps.
TEST(PortRangeTest, RejectsWrapAroundCount) {
    auto const wrapped = PortRange::try_from(65'530, 10);
    EXPECT_TRUE(wrapped.is_none());
}
```

Run the focused test command (`./ours test 'PortRangeTest.*'`) and confirm it
**fails for the right reason** (missing behavior or wrong result — not a typo
or missing include). For compile-time contracts (`= delete`, `requires`,
`static_assert`), confirm the invalid use fails to compile.

### 2. GREEN — minimal correct implementation

Write the smallest clean implementation following `modern-cpp-development` and
`kernel-design` that makes the test pass. Do not sneak in speculative features
or unrelated refactors during GREEN.

Run the focused test again and confirm it passes.

### 3. REFACTOR — tighten under green tests

With tests green, simplify structure, extract clear invariants, check padding
and disassembly on hot paths, and run `./ours check` (`cpp-write-and-verify`).
Re-run the focused test after refactoring, then run `./ours test` (or
`./ours commit`) once before finishing.

## The Prove-It pattern for bug fixes

Never fix a bug before reproducing it in a test:

1. Reproduce with the cheapest tier that hits the bug (host test or `KTEST`;
   for races, add `--repeat N` or `--profile tsan` / `--profile numa`).
1. Watch the test fail on the unfixed code.
1. Apply the root-cause fix (`systematic-debugging`).
1. Watch the test pass (and survive `--repeat N` for race fixes).
1. Run `variant-analysis` to check whether sibling paths need the same test.

## Writing strong freestanding C++26 tests

- **Test observable state, not call sequences:** assert returned `Status`/
  `Result`, resulting state, and side effects visible through the public
  interface. Fragile mocks that assert internal helper call order break on
  every valid refactor.
- **DAMP over DRY in test bodies:** each test case should read as a complete,
  self-contained specification. Prefer clear local setup over opaque shared
  helpers that hide preconditions.
- **Prefer real implementations -> fakes -> stubs -> mocks:** test against
  real `ustl`/`ktl` structures or small in-memory fakes (e.g. fake clock or
  `ChainLockTestAccess`) rather than interaction mocks.
- **No arbitrary sleeps for synchronization:** in multi-threaded `KTEST` or
  host concurrency tests, synchronize with `sync::Event`, atomic barriers, or
  condition loops with bounded timeouts — never `sleep(50ms)` hoping another
  CPU finished. Document the exact period whenever a test legitimately tests a
  timer deadline.
- **Test failure and boundary paths explicitly:** empty ranges, `0`, overflow
  boundaries, `Status::OutOfMem` / allocation failure (`mm_test_alloc_failure`),
  revoked handles/badges, concurrent teardown, and `const` vs mutable
  overloads.
- **Check UB and memory errors on host tests:** whenever touching pointers,
  lifetimes, atomics, or intrusive containers, run `--profile asan`,
  `--profile lsan`, and `--profile tsan` on the host suite.
- **Separate reproduction from implementation when stuck:** for subtle bugs,
  spawn a fresh subagent to write the failing test strictly from the bug
  description and contract before writing the fix.

## Red flags

- Editing production code before writing and running a failing test
- Adding a `kernel_test` without registering its suite in
  `build/test_scopes.json`
- Writing a test that passes immediately on unchanged code and trusting it
- Using `sleep` to paper over a race in a test instead of deterministic
  synchronization
- Running the same test command twice with no intervening edit as reassurance
- Claiming a fix works from host compilation alone when kernel paths changed
  (run `verify`)

## Verification checklist

- [ ] Every new behavior or bug fix has a test at the cheapest tier that
      covers the real boundary (`static_assert`, host `gtest`, or `KTEST`)
- [ ] The new test failed on the old code for the expected reason before the
      fix landed
- [ ] New `kernel_test` suites are registered in `build/test_scopes.json`
- [ ] Concurrency/lifetime code was tested with sanitizers (`asan`/`tsan`/
      `lsan`) or `--repeat N` where applicable
- [ ] Focused tests and the scoped `./ours test` (or `./ours commit`) pass
      cleanly after the final refactor
