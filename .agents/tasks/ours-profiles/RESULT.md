# ours-profiles: profiles for `./ours test`

**Date**: 2026-12-24

## Delivered
`build/profiles.json`, `scripts/profiles.py`, `--profile` on `./ours test`,
`boot_check.py` and `./ours emu start`; `//build/verify` generated from the
file. `--all`, `--full` and `--variant` are gone.

## Verification
- `--profile verify`: passed, and a second run booted nothing.
- `kernel-ubsan`, `high-mem`, `numa` and `numa-truncated` passed run one by
  one.
- The default, a repeated and a named run, and `emu start --profile numa`.
- The script tests and `./ours check`.

## Deviations from the design
- No `commit` set: it was the `default` profile under a second name.
- `up` and the others run `ktest` too, as the GN steps already did.
- `--numa` builds in `<out>/verify-numa`, not in `out/numa.x86`.

## Found along the way
- There is no `pmnode.test` command: `43d23809` made it `KTEST(PmNode, ...)`.
  The kernel shell said nothing about an unknown name, so typing it looked like
  a hang. The `numa` profile first listed it, copied from the old nightly step;
  `ktest` covers it, and a profile runs no console command.
- `PageQueues.FilesPagesByKindAndAgesThem` failed once in `low-mem`, then
  passed ten times alone and once in the whole suite. No kernel source
  differs from the baseline.

## Not done
`full` has not passed end to end; `nightly.yaml` has not run in CI.
