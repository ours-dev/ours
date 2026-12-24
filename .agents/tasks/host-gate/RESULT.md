# host-gate: machine-wide queue for builds and boots, and `./ours emu`

**Date**: 2026-12-23

## Delivered
On `feat/host-gate`, not committed: `scripts/host_gate.py`,
`scripts/emu_instances.py`, `scripts/emu.py`, the gate wired into every boot
and ninja call of the scripts, and `./ours emu` in place of `run qemu`,
`debug qemu` and `debug add-disk`. `build/ccache.conf` allows 25G. Outside the
tree: 17 build directories configured before the cache got its
`compiler_launcher` line added to `args.gn` by hand, which keeps their other
arguments where re-running `tools/set.py` would drop them.

## Verification
- Every `scripts/test_*.py` passes.
- `./ours test` in the final form: both images boot, host tests 204 passed,
  ktest 186 passed, 0 failed, 40 skipped, 55 s in all.
- A fresh, fully cached build: 14 to 15 s at a load of 18 to 21. The first
  build of the project root's `out/bringup.x86` with the cache: 16 s, 1048 of
  1049 compiles hit.
- `emu start`, `list`, `show`, `stop` and `start --debug` against real
  emulators.
- Not run: `emu start --console`, `emu add-disk`, `./ours test --all`, the
  coverage and fuzz commands.
- Not measured: that the desktop stays smooth, which needs every worktree to
  carry the change.

## Deviations from the design
None

## Found along the way
`scripts/new_worktree.py --help` tries to make a branch called `--help`. Not
fixed. The verify skill called `kshell_run.py` directly, which failed
`test_ours_cli.py`; fixed.

## Not done
- The 25G limit holds only once every worktree in use has this
  `build/ccache.conf`: one that says 10G trims the shared cache back to it.
- Running ktest in shards on several QEMUs, its 43 s being most of a
  verification; timing tests may not stand it.
- Old `out/` directories hold about 129 GB. Not deleted.
- A call of `prebuilt/ninja/ninja` or `qemu-system-x86_64` by hand queues for
  nothing.
- `./ours test --all` holds the build slot for the whole matrix, so other
  builds wait for all of it.
- The fuzzers' own runs are not queued or clamped, only their build.
