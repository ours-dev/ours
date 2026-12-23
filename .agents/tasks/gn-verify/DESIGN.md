# gn-verify: run the verification variants from the GN build

**Date**: 2026-12-22
**Status**: Accepted

## Problem

Each variant has a script of its own that configures a build directory, builds
and runs: `san_host.py`, `fuzz_host.py`, `verify_matrix.py`. Nothing makes
anyone run them, and none is in the commit hook or CI. Wanted: one GN build
says what has to run, and `ninja -C <out> verify` runs it.

## Goals and non-goals

Not a goal: putting `verify` in the commit hook or CI, or long fuzz campaigns.

## Design

GN only writes the graph, so a test run is an `action` that writes a stamp.

| Target in `//build/verify` | Holds |
|----------------------------|-------|
| `verify` (`ninja verify`) | host tests, plain and under ASan with UBSan, TSan and LSan, and the `default`, `up`, `low-mem`, `ubsan-kernel` boots |
| `verify_full` | `verify`, and the `high-mem`, `numa-4`, `numa-trunc` boots |
| `coverage` | `cov_host.py` and `cov_kernel.py`, each with a build directory inside this one |
| `host_tests` | the host test groups, moved here from `//:default`, which depends on it |

Host, sanitizers: one more host toolchain for each sanitizer (`host-asan`,
`host-tsan`, `host-lsan`, `host-tysan` in `//build/toolchain/ours`). Inside one `host_toolchain` names itself, so the `($host_toolchain)` labels of
the test groups resolve to the sanitizer build.

Kernel, same images: `up`, `low-mem` and `high-mem` differ only in the
environment QEMU gets, so each is one action on the images of this directory.

Kernel, different images: `ubsan-kernel` and the NUMA boots need other build
arguments. Each runs `tools/set.py` and `ninja` for a build directory inside
this one.

What runs a test or a boot and writes the stamp is one script,
`build/verify/run.py`. It decides nothing about what exists: GN does.

## Ordering

One QEMU at a time, and no compile beside it, since some kernel tests count
what other CPUs do in a window of time. The boots are a chain: the first
depends on the host test runs, each later one on the one before. A failure
therefore stops the boots after it.

## What runs again

- A host test run: when any test binary or fuzz corpus changes (a depfile).
- A boot of this directory's images: when an image changes.
- A nested build: every time, since GN cannot see its inputs. Its boot is
  skipped when its images are the ones that passed before.

A test that reads any other file at run time is not rerun when that file
changes.

## Portability

The actions use only `prebuilt/` tools and `python3`. The sanitizer runtimes
still have to be fetched with `scripts/fetch_llvm_runtimes.py`, and the run
says so when they are missing.

## Alternatives considered

- A second set of kernel toolchains for the UBSan and NUMA kernels: no nested
  ninja, but it doubles `build/toolchain/ours` and every switch set for two
  boots.
- Path rules that pick what to run from a diff: a second account of the
  dependencies ninja already has.

## Decisions

- Host and kernel both run from GN (user, 2026-12-22).
- One QEMU at a time, in a chain.

## Testing and verification

`scripts/test_verify_run.py` for the runner: stamps, depfile, skip, failure.
The graph itself is shown by running `ninja verify`, then again with nothing
changed.

## Open questions

- Deleting `san_host.py` and `verify_matrix.py`: the user's decision, after
  `verify` has passed.
- CI and the commit hook do not run `verify` yet.
- Long fuzz campaigns stay with `fuzz_host.py`; the seed corpora run as
  ordinary host tests.
