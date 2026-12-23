# verification-framework: multi-tier verification expansion for ours

**Date**: 2026-12-20
**Status**: Accepted

## Problem

`ours` had unit/integration tests (`host_tests`, `ktest`, `routing_checks`, `counters_checks`), dual-image boot checks (`boot_check.py`), coverage (`cov_host.py`, `cov_kernel.py`), and MM allocation fault injection (`ours::mm::test::AllocationFailure`), but lacked four high-leverage verification layers:

1. Host sanitizer (`asan-ubsan`) and coverage-guided `libFuzzer` execution for binary/protocol parsers (`wire`, `component` manifest, `obi`).
2. Zero-dependency property-based and stateful model-based testing with automatic sequence shrinking for complex state machines (`ours.btreefs`, `kernel/mm` `ProtectionRanges`).
3. A shared behavioral contract test verifying that `//system/lib/testing/fake_kernel` stays faithful to real `ours` kernel syscalls (`docs/guide/05-testing-and-debugging.md`).
4. An automated configuration and hardware-topology matrix runner exercising `ubsan-trap`, UP (`SMP=1`), low memory (`MEM=128`), high memory (`MEM=3072`), and NUMA (`NUMA=1`, `NUMA=33`).

## Goals and non-goals

Goals (Phase 1):
- Share commit-verified upstream LLVM archive extraction between coverage tools and host compiler-rt sanitizer/fuzzer runtimes (`scripts/llvm_archive.py`, `scripts/fetch_llvm_runtimes.py`).
- Add host-only `asan-ubsan` and `fuzzer` GN variants plus dedicated runners (`scripts/san_host.py`, `scripts/fuzz_host.py`).
- Provide `ours_fuzzer()` (`//build/testing/fuzzer.gni`) that runs in deterministic corpus-replay smoke mode on normal builds and links `-fsanitize=fuzzer` in the `fuzzer` variant.
- Provide zero-dependency host PBT (`//system/lib/testing/pbt`) with deterministic seeding and delta-debugging shrinking, plus model-based suites for `ours.btreefs` and `ProtectionRanges`.
- Provide a single-source syscall contract suite (`//system/lib/testing/contract`) running against both host `fake_kernel` and the real vDSO in the dev (`rel`) image.
- Provide `scripts/verify_matrix.py` composing `tools/set.py` and `boot_check.py`.

Non-goals (deferred to Phase 2/3):
- Long-running soak runner, non-MM syscall/driver fault injection, mutation testing, kernel ring-buffer tracing (`ktrace`), QEMU syscall grammar fuzzer, KASAN, and third-party PBT vendoring.

## Design

### Runtime extraction and host variants

`scripts/llvm_archive.py` factors out compiler probing, commit verification against the archive's `bin/clang`, HTTPS download, and symlink-safe extraction. `scripts/fetch_llvm_coverage.py` and `scripts/fetch_llvm_runtimes.py` both delegate to it so no unverified binary ever lands in `prebuilt/clang/`.

Because `//build/toolchain/ours:host` is a single toolchain shared by host build tools and tests, `config("fuzzer")` passes `-fsanitize=fuzzer-no-link,address,undefined` globally while `ours_fuzzer()` appends `-fsanitize=fuzzer` only on fuzzer executables when `"fuzzer"` is in `toolchain_variant.tags`. In all other host builds, `ours_fuzzer()` links `//system/lib/testing/fuzz:smoke_main`, which replays checked-in seeds and deterministic inputs so fuzz targets never bitrot. `//:fuzzers_manifest` emits `<out>/fuzzers.json` from GN metadata for zero-duplication discovery by `scripts/fuzz_host.py` and live-fuzzer exclusion in `scripts/host_tests.py`.

### Zero-dependency PBT

`//system/lib/testing/pbt` provides `pbt::Rng` (`SplitMix64`), `pbt::Config::from_env()` (`OURS_PBT_SEED`, `OURS_PBT_ITERS`), `pbt::for_all()`, and `pbt::check_state_machine<Op>()` with bounded delta-debugging (`ddmin`) shrinking and reproducible failure reports.

### Shared Fake-vs-Real syscall contract

`//system/lib/testing/contract:core` compiles strictly against `<ours/vdso.hpp>` with a freestanding `contract::Reporter` callback interface (no `<iostream>`, no STL heap). `host_contract_test` links it against `//system/lib/testing/fake_kernel` + GTest; `syscall_contract` links it against the real vDSO as an eager component in `kernel/products/image/dev/BUILD.gn`, gated by `"syscall_contract: passed"` in `boot_check.py`. Rights enforcement and cross-table handle transfer remain explicitly outside `fake_kernel`'s contract.

### Config and topology matrix

`scripts/verify_matrix.py` defines `quick` (`default`, `up`, `low-mem`, `ubsan-kernel`) and `full` (+ `high-mem`, `numa-4`, `numa-trunc`) profiles, reusing `tools/set.py` and `boot_check.py` sequentially to avoid host CPU skew across timer-sensitive `ktest` runs.

## Alternatives considered

- **Checking compiler-rt `.dylib`/`.a` binaries into git**: Rejected to avoid 100+ MiB version-coupled binary churn; commit-verified on-demand extraction matches `fetch_llvm_coverage.py`.
- **Vendoring RapidCheck or FuzzTest for PBT**: Rejected for Phase 1 to avoid adding external build complexity before validating what stateful kernel/library models need.
- **Putting `-fsanitize=fuzzer` globally in the host variant**: Rejected because `host = true` instruments build tools and GTest executables, causing duplicate `main()` link failures.
- **Building a new kernel MM fault-injection framework in Phase 1**: Rejected because `ours::mm::test::AllocationFailure` (`MM_TEST_ALLOC_FAILURE`) already exists; Fake-vs-Real syscall contract testing closes a completely uncovered gap instead.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Phase 1 scope | Panoramic blueprint + 4 Phase 1 pillars / Host-only / Kernel-only / All 7 at once | Panoramic blueprint + 4 Phase 1 pillars | Approved | 2026-12-20 |
| Compiler-rt runtimes | On-demand commit-verified fetch / Check into git | On-demand fetch + offline smoke mode | Approved | 2026-12-20 |
| PBT dependency | Zero-dependency in-tree / Vendor third-party | Zero-dependency `//system/lib/testing/pbt` | Approved | 2026-12-20 |
| Kernel-side Phase 1 pillar | Fake-vs-Real syscall contract / New fault injector | Syscall contract suite | Approved | 2026-12-20 |

## Testing and verification

- Python unit tests: `python3 -m unittest discover -s scripts -p 'test_*.py'`
- Host targets (fuzz smoke, PBT, host contract): built and executed in `out/verify-vf`
- User target (`syscall_contract` ELF): built in `out/verify-vf` (`user-x86`)
- Formatting and lint: `clang-format`, `clang-tidy`, `gn format`, `scripts/lint_docs.py`
- Full QEMU boot (`boot_check.py`) and matrix (`verify_matrix.py`): verified once pre-existing WIP compilation errors in the worktree (`system/lib/elfload/src/binder.cpp`, `system/service/counters/src/counters.cpp`, and kernel enum-bitmask operators) are resolved.
- Live `san_host.py` and `fuzz_host.py` execution on macOS: requires running `python3 scripts/fetch_llvm_runtimes.py` once to extract the matching compiler-rt libraries.

## Open questions

None
