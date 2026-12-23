# gn-verify: every variant run from GN

**Date**: 2026-12-22

## Delivered

- `verify`, `verify_full` and `coverage` targets (`build/verify/`), and a
  `host_tests` group split out of `//:default`.
- A host toolchain for each of ASan with UBSan, TSan, LSan and TySan, so the
  plain and the sanitized tests come from one `gn gen`.

## Verification

On a copy holding `HEAD` plus these changes: host tests 198 of 198, plain and
under ASan and UBSan, TSan and LSan; dbg and rel boots with 4 CPUs, 1 CPU,
128 MiB and the kernel UBSan build. Line coverage: host tests 80.4%, kernel tests 71.1%.

TySan, run by itself, passed 121 and failed 77: most reports are inside libc++
and gtest, four tests crash in its runtime, and it is left out of `verify`.
MemorySanitizer has no macOS support.

## Deviations from the design

None: the kernel UBSan and NUMA kernels are nested builds, as designed.

## Found along the way

Each made a step wrong or stuck, and is fixed here:

- The distribution manifest actions declared a depfile they never wrote, so the
  images were repacked on every build.
- `tests/dist-smoke` rebased a path twice, which failed any build directory
  deeper than two levels.
- `cov_kernel.py` asked for the tests with `ktest list`, which now runs them
  all, so it found none and reported the boot's coverage alone.

`Timer.ForwardLatenessHoldOffAndRestartCancel` failed intermittently and
turned `verify` red; it was fixed apart from this work, in `eb867db25`.

## Not done

- `verify_full` has not been run.
- Removing `san_host.py` and `verify_matrix.py` is undecided.
- CI and the commit hook do not run `verify`.
