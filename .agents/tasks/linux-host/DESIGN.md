# linux-host: build and test ours on an x86_64 Linux host

**Date**: 2026-12-27
**Status**: Implemented

## Problem
Every CI job runs on `macos-15`, and GitHub often cannot assign one: the runs
of 2026-12-24..27 carry "The job was not acquired by Runner of type hosted"
and "Due to capacity constraints, jobs targeting macOS arm64 runners may
experience longer queue times". Nothing builds anywhere else:
`build/prebuilt.json` pins `mac-arm64` only, and the other branch of
`build/config/compiler/clang.gni` points at `llvm-22`, symlinks into the dev
container. Ticket T-0017. This reverses the "Linux hosts" non-goal of
`archive/2611/ci-pipeline`.

## Goals and non-goals
`./ours setup prebuilt` and `./ours test` pass on an x86_64 Linux host, CI and
nightly run there, and a macOS arm64 machine works as before.

Not now: linux-arm64 hosts; the debugger check, flame graphs, sanitizer and
coverage runs on Linux.

The host (what builds) and the target (what the kernel runs on) are separate.
This changes the host; CI runs a job per target.

## Design
- **Manifest.** `build/prebuilt.json` holds one tool table per host, under
  `hosts`. `./ours setup prebuilt` installs the table of the machine it is on.
- **Toolchain.** The same LLVM release on both hosts, in the same directory
  (`prebuilt/clang/llvm-23`). Host programs link that release's own libc++
  statically, as they do on macOS, so headers and library match whatever the
  distribution ships. The `llvm-22` branch of `clang.gni` goes.
- **QEMU and GRUB.** From the distribution (`qemu-system-x86`, `ovmf`,
  `grub-efi-amd64-bin`, `grub-common`, `mtools`). `./ours qemu` takes the four
  paths it needs from one table keyed by host.
- **CI.** `ci` and `nightly` on an Ubuntu x86_64 runner. `ci` is a matrix over
  target architectures, one job each (`./ours ci ... --arch`), the source
  checks running in the x86 job only. The matrix holds `x86` alone:
  `./ours configure bringup.riscv` and `bringup.arm` fail on unresolved
  dependencies today. What the x86 build compiles of riscv
  (`//kernel/arch/riscv/phys:entry`) stays covered; the rest of riscv is on the
  unmerged `feat/riscv*` branches, and arm has no sources. An architecture
  joins when it configures, saying then whether its job builds or also boots.

## Alternatives considered
- Homebrew's x86_64 Linux bottles for QEMU and GRUB, pinned like macOS: they
  expect Homebrew's prefix and would need relocating (not verified).
- Verify in an amd64 container on the Mac: emulated, loads the laptop, and is
  not the machine CI uses.
- Keep the macOS CI job beside the Linux one: keeps the capacity failures;
  the daily work runs macOS locally already.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Linux host | x86_64 / arm64 | x86_64 | - | x86_64, 2026-12-27 |
| QEMU, GRUB on Linux | distro / pinned | distro | - | proceeding, open |
| macOS job in CI | drop / keep | drop | - | proceeding, open |
| A CI job per target | yes / no | yes | - | yes, 2026-12-27 |

## Testing and verification
Unit tests for the manifest and host tables; on the Mac, `./ours test --all`
unchanged. Linux can only be verified on a Linux machine: a `ci/linux-host`
branch on GitHub.

## Open questions
- Which host programs assume macOS. Known only once they compile on Linux.
- Whether the older QEMU of the Ubuntu runner behaves differently enough to
  fail boots or tests.
