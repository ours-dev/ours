# ours-cli: one command to build, test and package

**Date**: 2026-12-22

## Delivered

`./ours` and `tools/ours.py`: `build`, `test` (`--all`, `--full`), `coverage`,
`package`, and one command for every other script a person runs.
`docker/runtime.dockerfile`. `scripts/san_host.py` and
`scripts/verify_matrix.py` are removed. Skills, `.agents/TOOLS.md`,
`.agents/README.md` and `docs/guide/` call `./ours`.

## Verification

- `python3 -m unittest discover -s scripts`: 292 tests pass.
- `./ours setup prebuilt --check`, `./ours check docs`, `./ours perf stats
  --help` and `./ours package --context-only` ran for real.
- `./ours test` on a clean checkout with these changes: both images and the 198
  host tests passed. The first `ktest` ended in the double fault recorded in
  `docs/repairs/261222/mm.md` item 1; run again alone it passed 167, skipped 41.

`--variant` and `--list` were added after those commits. On a clean checkout
`tsan` passed its 198 host tests, `up` passed both images and 127 kernel tests,
and `kernel-ubsan` passed both images; its `ktest` ended in a double fault once
and passed 167 when run again.

## Deviations from the design

None.

## Found along the way

- `boot_check.py` in the working tree requires `ps2 OK` on the rel image and the
  keyboard changes beside it do not print it yet.

## Not done

- The runtime image has never been built or booted.
- The development image waits for Linux toolchain pins.
