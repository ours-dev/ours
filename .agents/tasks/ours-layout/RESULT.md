# ours-layout: the tools are one package, one directory per responsibility

**Date**: 2026-12-24

## Delivered
`tools/ours/` as in DESIGN.md; `scripts/`, the skill's `scripts/` and the flat
`tools/*.py` are gone, with no shims. Variants are one program each (`check
comments`, `fmt`, `disk`, `setup`, `ktest --icount`). The four GN scripts under
`build/` with hyphens now have underscores. Commit `e64cadeb`.

## Verification
- `./ours check`: all five checks pass.
- The 29 tool test files pass; two cases of `test_qemu_device.py` are skipped.
- Disk images are byte for byte the old scripts' (UUIDs held fixed).
- `./ours test`: both images, 206 host tests, ktest 212 passed, 0 failed.
- `ninja verify`: every step passes; `low-mem` failed once on a kernel test and
  passed on the rerun (below). `ninja coverage` builds both reports.
- `./ours test --profile numa`: ktest 225 passed, 0 failed.
- `./ours emu start`, `list`, `show`, `stop` on a real machine.
- Not run for real: `debug`, `vmware`, `fuzz`, `perf ab`, `perf step-count`,
  the downloads of `setup`, the `high-mem` and `numa-truncated` profiles, and
  the GitHub workflows.

## Deviations from the design
- `test/serial_log.py` was added: the patterns and limits `test/`'s modules
  share.
- Seen from outside: an emulator asked for by another command is listed under
  the command's words (`coverage-kernel`, not `cov_kernel`), and usage and
  error messages name the command, not the script.

## Found along the way
- Fixed, each with a test: `emu list` named emulators after the old script
  stems; `configure` started the debug menu's module by path, which could no
  longer import its package.
- Not fixed: `docs/repairs/261224/ours-verify.md`,
  `docs/repairs/261224/kernel-object.md`.

## Not done
- The eight hyphenated scripts under `kernel/` keep their names: the design
  covers `build/` only.
- `feat/riscv` will need its changes to `kshell_run.py`, `qemu_boot.py`,
  `cov_kernel.py`, `header_lists.py` and `scratch_dir.py` carried into the new
  homes (DESIGN.md, Open questions).
