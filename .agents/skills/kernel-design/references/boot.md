# Boot chain, phys, userboot, and namespace ADRs

Settled architectural decisions for early bring-up (`GRUB -> bootshim ->
physload -> physboot -> vmours`), image memory protection, `userboot`/`init`,
and userspace filesystems/namespaces.

## ADR-B1: Bring-up sequencing and `gktl::InitLevel`

- **Invariant:** Follow runtime execution order from `start_kernel` and fix the
  next blocking defect on the boot path; defer downstream bugs to tickets.
- **Init hooks:** Uncoupled boot work registers at a named `gktl::InitLevel`.
  Any required ordering between two hooks gets its own named level between
  them — never `Level + 1`.

## ADR-B2: `physload` shared runtime and build-ID module pairing

- **Decision:** `physload` owns the single phys runtime (console, BootMem,
  Aspace, ELF loaders, panic, OBI parsing), and phys modules (`physboot`, etc.)
  dynamically link against it via `PHYS_EXPORT` and `PHYS_MODULE("name", fn)`.
- **ABI safety:** Because modules share C++ struct layouts with `physload`,
  every module embeds a `PT_INTERP` build ID and `ModuleLoader` refuses any
  mismatch (must come from the same build). Modules are `loadable_module`
  targets stripped with `--strip-debug` (never `--strip-sections`).
- **OBI & options:** OBI is build-time baked (not runtime-appendable like ZBI).
  The bootloader command line stops at `ours::phys::BootOptions`; `vmours`
  reads kernel options solely from the OBI Config item, never via `Handoff`.
  `setup_handoff()` copies and re-bases `Handoff` spans through the physmap
  before physboot's identity map is discarded.

## ADR-B3: W^X image layout and `.init*` reclamation

- **Invariant:** `.init*` sections (`.init.text`, `.init.rodata`, `.init.data`,
  `.ccrt_init`) sit at the tail of the loadable image after `.bss`
  (`__init_end == __executable_end`) so `EarlyMem::reclaim_init_area()` can
  unmap them from the kernel address space (leaving VA claimed by `k:init` so
  stale pointers fault) before returning their frames to the PMM.
- **W^X:** Neither the kernel image nor the low-memory AP trampoline is ever
  mapped writable and executable simultaneously (trampoline code and data live
  on separate pages).

## ADR-B4: `userboot` -> `init` capability-routed component model (2026-10-04..05)

- **Decision:** Follow Fuchsia's component model
  (`docs/design/261004/component-framework.md`):
  - `userboot` is always the first user process and launches `userboot.next`
    (`bin/init` on `dev`, `bin/shell` on rootless `dev.dbg_1`).
  - `init` is the root component manager: retains VMEX for life, serves `/boot`
    from BootFS (granting Execute right only on `bin/` VMOs at ingest), routes
    capabilities per `meta/root.cm`, serves each component's `/svc`, and hosts
    `ours.process.Launcher` (which accepts an executable VMO and resolves no
    paths).
  - **Capability routing over startup handles (2026-10-05):** programs obtain
    resources via routed `/svc` protocols (`ours.resource.*`), not startup
    handles; only rootless programs (`userboot`, `dev.dbg_1` shell) take
    resource startup handles.

## ADR-B5: Per-process namespaces and composing `fshost` (2026-10-04, 2026-10-30)

- **Decision:** Follow Fuchsia per-process client-side namespaces — **no VFS
  process, no global mount table, no mount syscall** (reversing the 2026-09-26
  Linux VFS design).
- **Mechanics:**
  - Each process's namespace maps path prefixes to directory channels speaking
    `ours.io`, installed before `main()` via `ort_extensions_init()` (an empty
    weak definition in `ort` overridden by `fsio::install()`).
  - Static directory trees share `system/lib/ioservice` (read-only tree with
    `NodeKind::Remote` channel forwarding and zero per-open forwarding state);
    stateful filesystems (`memfs`) speak `ours.io` directly; flat parsers
    (`bootfs`) own no directory tree.
  - `system/service/fshost` composes `boot` and `tmp` at tree-build time and
    exposes the unified tree as `vfs`. Dynamic mounting remains undecided until
    a block device exists.
- **Debug gating:** All debug-gated kernel code keys off `KERNEL_DEBUG_LEVEL`
  (non-zero); never add a parallel `OURS_DEBUG` flag.
