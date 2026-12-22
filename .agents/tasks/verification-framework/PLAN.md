# verification-framework: Phase 1 implementation plan

**Date**: 2026-12-20
**Status**: Implemented

## Request

Introduce missing high-leverage verification capabilities into `ours` with a panoramic multi-tier blueprint and an executable Phase 1 covering host ASan/UBSan, coverage-guided libFuzzer with offline smoke fallback, zero-dependency PBT/model-based testing, Fake-vs-Real syscall contract testing, and a config/topology matrix runner.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Phase 1 scope | Blueprint + 4 Phase 1 pillars / Host-only / Kernel-only / All 7 | Blueprint + 4 Phase 1 pillars | Approved | 2026-12-20 |
| Host runtimes | On-demand commit-verified fetch / Commit binaries | On-demand fetch | Approved | 2026-12-20 |
| PBT implementation | Zero-dependency in-tree / Third-party vendor | Zero-dependency in-tree | Approved | 2026-12-20 |
| Kernel boundary sample | Fake-vs-Real contract / New MM fault injector | Fake-vs-Real contract | Approved | 2026-12-20 |

## Steps

1. Extract shared LLVM archive verification/extraction into `scripts/llvm_archive.py`, migrate `scripts/fetch_llvm_coverage.py`, and add `scripts/fetch_llvm_runtimes.py` specified first by `scripts/test_fetch_llvm_runtimes.py`.
2. Add host-only `asan-ubsan` GN variant and `scripts/san_host.py` specified first by `scripts/test_san_host.py`, verifying `gn gen` on `out/san-host`.
3. Add host-only `fuzzer` GN variant, `build/testing/fuzzer.gni` (`ours_fuzzer`), `system/lib/testing/fuzz:smoke_main`, `scripts/fuzz_host.py` (specified first by `scripts/test_fuzz_host.py`), `//:fuzzers_manifest`, and initial fuzz targets (`wire`, `component` manifest, `obi`).
4. Implement zero-dependency `//system/lib/testing/pbt` (with shrinking self-tests) plus model-based PBT suites for `ours.btreefs` and `kernel/mm` `ProtectionRanges`.
5. Implement `//system/lib/testing/contract` (host `fake_kernel` GTest runner + user `syscall_contract` component wired into `kernel/products/image/dev/BUILD.gn` and `boot_check.py`).
6. Implement `scripts/verify_matrix.py` (specified first by `scripts/test_verify_matrix.py`), update `.agents/TOOLS.md`, record task documents, and verify unit tests, builds, `clang-format`, `clang-tidy`, `gn format`, and `lint_docs.py`.

## Files

- `scripts/llvm_archive.py`
- `scripts/fetch_llvm_coverage.py`
- `scripts/fetch_llvm_runtimes.py`
- `scripts/test_fetch_llvm_runtimes.py`
- `build/config/variants/BUILD.gn`
- `build/config/ours/variants.gni`
- `scripts/san_host.py`
- `scripts/test_san_host.py`
- `build/testing/fuzzer.gni`
- `system/lib/testing/fuzz/BUILD.gn`
- `system/lib/testing/fuzz/smoke_main.cpp`
- `scripts/host_tests.py`
- `scripts/fuzz_host.py`
- `scripts/test_fuzz_host.py`
- `system/lib/wire/fuzz/{BUILD.gn,wire_fuzzer.cpp,corpus/*}`
- `system/lib/component/fuzz/{BUILD.gn,manifest_fuzzer.cpp,corpus/*}`
- `kernel/lib/obi/fuzz/{BUILD.gn,container_fuzzer.cpp,corpus/*}`
- `system/lib/testing/pbt/{BUILD.gn,include/pbt/pbt.hpp,src/pbt.cpp,test/pbt_test.cpp}`
- `system/lib/ours.btreefs/{BUILD.gn,test/BUILD.gn,test/ours_btreefs_pbt.cpp}`
- `kernel/mm/tests/{BUILD.gn,protection_ranges_pbt.cpp}`
- `system/lib/testing/contract/{BUILD.gn,include/contract/syscall_contract.hpp,src/syscall_contract.cpp,host_main.cpp,user_main.cpp}`
- `kernel/products/image/dev/BUILD.gn`
- `.agents/skills/verify/scripts/boot_check.py`
- `BUILD.gn`
- `scripts/verify_matrix.py`
- `scripts/test_verify_matrix.py`
- `.agents/TOOLS.md`

## Test plan

- `python3 -m unittest discover -s scripts -p 'test_*.py'` -> all tests pass
- Host binaries in `out/verify-vf`: `wire_fuzzer`, `manifest_fuzzer`, `container_fuzzer`, `pbt_test`, `btreefs_pbt`, `protection-ranges-pbt`, `host_contract_test` -> exit 0
- User target in `out/verify-vf`: `user-x86/obj/system/lib/testing/contract/syscall_contract` -> builds cleanly
- `python3 scripts/fuzz_host.py --list` -> lists all 3 fuzz targets from `out/fuzz-host/fuzzers.json`
- `python3 scripts/verify_matrix.py --list` -> lists all 7 matrix cells
- `clang-tidy` & `clang-format` on all new C++ files -> zero new warnings
- `python3 scripts/lint_docs.py .agents/tasks/verification-framework/DESIGN.md .agents/tasks/verification-framework/PLAN.md .agents/tasks/verification-framework/RESULT.md` -> clean
- Post-refactor boot verification: `python3 .agents/skills/verify/scripts/boot_check.py` and `python3 scripts/verify_matrix.py --profile quick`
