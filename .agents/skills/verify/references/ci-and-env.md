# Emulators, ccache, CI, and host environment

## Shared machine slot queue and `./ours run`

Builds and boots across all worktrees queue through
`tools/ours/common/host_gate.py` (1 build at `-j8` and 4 QEMUs concurrently)
so the desktop stays responsive. Wait time does not count against boot
timeouts. Always invoke `./ours build` rather than raw `ninja`.

Manage long-lived emulator lanes with `./ours run`:

```bash
./ours run start --name <lane>   # boots in background, returns at shell
./ours run console <lane>        # interactive terminal; Ctrl-] detaches
./ours run ls                  # all worktrees' running and queued lanes
./ours run show <lane>           # image, CPUs, RAM, serial log path
./ours run stop <lane>
```

- Pass `--image dbg` for the kernel shell (`rel` gives the user shell).
- Stop every lane you start by name. Never run `stop --all` or stop another
  session's lane.
- Override limits only when explicitly needed: `OURS_GATE=0`,
  `OURS_QEMU_SLOTS`, `OURS_BUILD_JOBS`.

## Shared compiler cache (`ccache`)

All worktrees share one ccache (`build/ccache.conf`): ~6 s warm build vs ~40 s
cold. `./ours build config` writes
`compiler_launcher = "//prebuilt/ccache/ccache"` automatically when present.

- Install once per machine: `./ours setup ccache`.
- Inspect stats or verify wiring: `./ours build cache` / `./ours build cache
  --check`.
- Rule out cache corruption: configure a fresh `--out` with
  `./ours build config <product>.<arch> --args 'compiler_launcher=""'` and
  rebuild.

## CI, nightly, and releases

- **PR / push CI (`.github/workflows/ci.yaml`):** runs `./ours test ci all`
  (pre-commit checks since merge base + tool unit tests + `./ours test --all`
  in `out/ci.x86` with 180 s timeout). Reproduce a red CI run locally with:

  ```bash
  ./ours test ci all --base origin/baseline/20260824
  ```

  Sub-stages `check`, `verify`, and `artifacts` also run individually.
- **Nightly (`.github/workflows/nightly.yaml`):** runs `./ours test ci nightly`
  (`high-mem` + `numa` with kernel tests). `./ours ticket nightly` files
  tickets for failures.
- **Releases (`.github/workflows/release.yaml`):** pushing tag `v*` builds,
  boots, and publishes both images, `.debug.json`, `bootshim`, and
  `SHA256SUMS`. Boot a downloaded release without a build tree:

  ```bash
  gh release download <tag> -R ours-dev/ours -D rel
  (cd rel && shasum -a 256 -c SHA256SUMS)
  SHIM=$PWD/rel/bootshim IMAGE=$PWD/rel/kernel.dev.obi ./ours run start --console
  ```

## Host toolchain setup

- Sync pinned host prebuilts (`build/prebuilt.json`): `./ours setup prebuilt`
  (verify with `--check`).
- On Ubuntu 24.04 Linux, QEMU/OVMF/GRUB come from apt:
  `apt-get install qemu-system-x86 ovmf grub-common grub-efi-amd64-bin mtools`.
- Host binaries link static libc++ (`//build/config/host:libcxx`); on macOS,
  `otool -L` should list no `libc++.1.dylib` (if it does, `prebuilt/` is
  missing `lib/libc++.a`).
