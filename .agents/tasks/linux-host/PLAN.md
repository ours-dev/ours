# linux-host: the steps to an x86_64 Linux build

**Date**: 2026-12-27
**Status**: Implemented

## Request
"Make a plan, then keep going by it": stop depending on macOS for building and
testing, on x86 machines, which GitHub has more of. Ends at a green Linux CI
run on a side branch; merging into the baseline is asked separately.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Commit and push `ci/linux-host` | ask / assume | ask | - | |

## Steps
1. Manifest per host, with the linux-x64 pins. First: `test_prebuilt.py`
   installs this host's table and refuses a host without one.
2. Build: Linux uses `llvm-23` and its static libc++. Check: the Mac build's
   commands do not change.
3. `./ours qemu` finds QEMU, firmware and GRUB per host. First: a test of the
   table.
4. CI and nightly on Ubuntu. First: `test_ci.py`.
5. CI as a matrix over target architectures, `x86` alone for now. First:
   `test_ci.py`.
6. Push `ci/linux-host`, fix what the runner finds, until green.

## Files
- `build/prebuilt.json`, `tools/ours/setup/prebuilt.py`: tables per host.
- `build/config/compiler/clang.gni`, `build/config/host/BUILD.gn` (was
  `config/mac`), `build/config/BUILDCONFIG.gn`: the Linux host toolchain.
- `tools/ours/emu/qemu.py`, `vmware.py`, `cli.py`: host paths.
- `tools/ours/ci.py`: `--arch`.
- `.github/workflows/ci.yaml`, `nightly.yaml`, `release.yaml`: the runner and
  the matrix.

## Test plan
`python3 -m unittest discover -s tools/ours/tests` passes; `./ours test --all`
passes on the Mac; the `ci` workflow passes on `ci/linux-host`.
