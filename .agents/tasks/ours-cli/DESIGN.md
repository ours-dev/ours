# ours-cli: one command to build, test and package

**Date**: 2026-12-22
**Status**: Accepted

## Problem

Building, testing and packaging take different commands: `tools/set.py`,
`ninja`, `boot_check.py`, `ci.py`, the fetch scripts. Nothing says which to run,
and a machine that lacks a tool finds out half way through. Nothing packages a
build as a Docker image.

## Goals and non-goals

Goals: one command line for everything a person runs here, and both Docker
images; a missing prerequisite named before anything runs.

Not goals: a graphical interface; a second account of what is built or tested.

## Design

`tools/ours.py` turns a subcommand into the commands that already exist. It
holds no list of targets or tests: GN and the existing scripts do.

| Subcommand | Runs |
|------------|------|
| `build` | `tools/set.py` if the directory is new, then `ninja` |
| `test` | `boot_check.py`: host tests, both images, kernel tests |
| `test --all` | `ninja verify` |
| `test --full` | `ninja verify_full` |
| `test --variant NAME` | that step of `//build/verify` alone |
| `test --list` | the names, asked of GN |
| `coverage` | `ninja coverage` |
| `package` | builds, then makes the runtime image |

`--out` names the build directory, `out/bringup.x86` unless given. A plain
`test` hands options it does not know to `boot_check.py`.

Every other script a person runs is a command too (`setup`, `ktest`, `fuzz`,
`run`, `debug`, `disk`, `perf`, `check`, `fmt`, `ci`, `docs`, `worktree`),
listed by `./ours --help`. Such a command becomes the script: the arguments go
on as given, from the caller's directory, and no tool is checked first, since
`setup` is how the tools get there. The scripts stay where they are, so GN, the
git hooks, CI and the hooks in `.claude/` call them as before. A test requires
every script to be a command or named as internal.

### One variant

A variant is a `host_tests_*` or `boot_*` step of `//build/verify`, named by the
rest of its name with `_` as `-`: `tsan`, `kernel-ubsan`. `./ours` asks GN for
the list, so it keeps none. A host step has no dependency on other steps and is
built by ninja. A boot step depends on the one before it, which is how `verify`
orders them, so asking ninja for it would run the chain: `./ours` asks GN for the
step's arguments and runs its script itself, after building the images if the
step does not build its own.

### Runtime image

For someone who wants to boot the system with Docker and nothing else. The
disk QEMU boots (`esp.img`: GRUB, the boot shim, one kernel image) is made on
the host by `qemu_boot.build_esp`, so the image holds only Debian's
`qemu-system-x86`, the two firmware files and that disk. `docker run -it` gives
the serial console. It emulates the CPU, so it needs no privileges.

### Development image

For building and testing without the host's tools. `docker/dev.dockerfile`
exists, but the pinned toolchain in `build/prebuilt.json` is macOS only, so a
build inside it would use whatever LLVM `apt.llvm.org` serves that day. It
waits for the Linux pins.

## Alternatives considered

- GRUB and mtools inside the runtime image: the container would assemble the
  disk at every start, and carry two more tools to do what the host already did.
- Moving the scripts into one package: every caller changes, for the same
  command line.
- A web or terminal UI: nothing here needs one that a command does not give, and
  CI could not use it.

## Decisions

- Both images are wanted (user, 2026-12-22).
- The command line is the one entry and the scripts do not move (user,
  2026-12-22). `san_host.py` and `verify_matrix.py` are gone: `verify` and
  `verify_full` run what they ran.
- The runtime image is not built for now (user, 2026-12-22).

## Testing and verification

`scripts/test_ours_cli.py` checks which commands each subcommand runs, and the
files the runtime image is built from, with the commands replaced. The image
itself is verified by building it and booting it to the shell's last line.

## Open questions

- Building the runtime image, when wanted, downloads `debian:trixie-slim` and
  `qemu-system-x86`: needs the user's approval.
- Which tag, and whether the image is ever pushed to a registry.
