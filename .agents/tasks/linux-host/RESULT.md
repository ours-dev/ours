# linux-host: ours builds and tests on x86_64 Linux, and CI runs there

**Date**: 2026-12-27

## Delivered
- `29cd9e97c`: a tool table per host with the linux-x64 pins, the same LLVM on
  both hosts, QEMU and GRUB from the distribution on Linux, `./ours ci --arch`,
  CI as a matrix over target architectures, and nightly on `ubuntu-24.04`.
- `43e3cfe86`: the two tests that only held on macOS.

Both are on `ci/linux-host`; neither is in the baseline yet.

## Verification
- Mac: `./ours test --all`, host tests 242 passed, ktest 303 passed and 18
  skipped, debugger check passed; the Mac build's 1568 commands unchanged.
- Linux CI, run 52160765069, second attempt: script tests, both boots, host
  tests 242 passed, ktest 302 passed and 18 skipped, artifacts; 3.5 minutes
  with warm caches.
- Not verified: the nightly workflow on Linux; a Linux developer machine (only
  the CI runner).

## Deviations from the design
None

## Found along the way
- Mach-O had hidden that `options-test` declared no log domain.
- `TimerShare.NotStarvedByASlowerTimer` failed once in two runs on Linux:
  T-0018.

## Not done
- Merging into the baseline, asked separately.
- The debugger check, flame graphs, sanitizer and coverage runs on Linux
  (DESIGN.md, non-goals).
- Targets other than x86 in CI: riscv and arm do not configure.
