# Boot chain and userspace startup

The chain is GRUB (Multiboot2), bootshim, physload, physboot, vmours.

## How bring-up work is ordered

Follow the runtime execution order from `start_kernel` (`kernel/top/main.cpp`)
and fix whatever the boot reaches next. A known defect further down the boot
path gets a ticket (`./ours ticket new`) and is deferred, however severe;
jumping between modules is what the user wants to avoid.

Work that belongs to no single caller is an init hook at a named
`gktl::InitLevel` (`kernel/lib/gktl/include/gktl/init_hook.hpp`): it runs once
its level is up and before the next one starts. An order between two hooks is a
level of its own between them, never `Level + 1` (T-0077).

## phys

- physload owns the entire phys runtime: console, BootMem, Aspace, ELF loaders,
  panic, print, OBI parsing. Modules are dynamically linked against it, GRUB
  style, so the system has exactly one of each. The point is one copy of that
  machine code shared by physboot and physload, not the freedom to swap builds.
- Modules share raw C++ struct layouts with physload, which is only safe when
  both come from the same build. Every module carries a PT_INTERP build id
  (`kernel/phys/kernel_elf_interp.gni`), and `ModuleLoader` refuses a module
  whose id differs from physload's own. Keep that check. Zircon uses a fixed
  entry symbol and relative-only relocation; this tree deliberately keeps
  descriptor-based entry and GOT symbol binding, and borrows only the build-id
  pairing.
- `PHYS_EXPORT` marks the module ABI; adding a symbol to it is one
  `PHYS_EXPORT`, never a source file copied into a module.
- A module declares its entry with `PHYS_MODULE("name", init_fn)`, never a
  fixed entry symbol or ELF entry address.
- Modules are GN `loadable_module`s on `default_shared_library_configs`, never
  `kernel_elf_binary`. Package them with `--strip-debug`, never
  `--strip-sections`: the loader needs the section headers.
- Treat the existing `kernel/phys` structure as provisional and check it
  against this shape before extending it.
- OBI bakes its item and string tables at build time and cannot be appended to
  at run time (unlike Zircon's ZBI), so some shim facts travel in a
  side-channel struct.

## Image layout

physboot loads vmours as one contiguous allocation and the kernel later frees
the `.init*` region, so those sections sit at the tail of the loadable image
(`kernel/kernel.ld`: `... .bss, .init.text, .init.rodata, .init.data,
.ccrt_init`, with `__init_end == __executable_end`). Don't move `.bss` back
behind them.

The image is never writable and executable at once, and neither is the AP
trampoline in low memory: its code page and its data page are mapped apart.
At the end of the boot `EarlyMem::reclaim_init_area()` takes `.init*` out of the
kernel's address space before its frames go to the page allocator. The addresses
stay claimed by the `k:init` area, so a pointer kept into them faults. The
`BootMappings` suite walks the page tables for both (T-0077).

What `Handoff` points at is read through the physmap: `setup_handoff()` copies
the record and re-bases its spans, since physboot's identity map goes early.

## Boot options

The bootloader command line is a phys-stage input only: it reaches
`ours::phys::BootOptions` (`kernel.phys.next`, `kernel.name`, `aslr.disabled`)
and stops there. vmours reads its options from the OBI Config item through
`ours::boot::boot_package()`. Never carry the command line in `Handoff`; a new
kernel option belongs in the OBI container.

## userboot and init

userboot is always the first user process, and it starts what
`userboot.next` names: Zircon's `kernel.select.userboot` picks the userboot
binary. The dev image sets `userboot.next=bin/init`, dev.dbg_1
`userboot.next=bin/shell`. Say "what userboot starts next", and never name a
field `userboot` when its value is the next program.

On dev, init is the root of the component framework, ours's counterpart of
Fuchsia's component_manager (`docs/design/261004/component-framework.md`,
decided 2026-10-04). It keeps VMEX for life, serves `/boot` from the BootFS
itself, starts the components its root manifest (`meta/root.cm`) names,
routes their capabilities, serves each one's `/svc`, and hosts
`ours.process.Launcher`. dev.dbg_1 has no root: userboot starts the shell
directly, as Fuchsia's userboot tests run without component_manager.

Programs reach capabilities by path, not by startup handle (the user's
call, 2026-10-05): a resource is a protocol the root serves in `/svc`
(`ours.resource.*`, with `ours_resource::get()` the client), granted by
routing. Only what runs without a root -- userboot, and dev.dbg_1's shell --
takes resources as startup handles.

User programs install under `bin/` in the user BootFS, as Zircon's do under
`/boot/bin`; userboot stays at the top level of the kernel package, where the
kernel looks it up. Code never spells a program's name: it includes the header
`user_program_names()` generates from the install names
(`//system/user_program_names.gni`).

## Filesystems and namespaces

Follow Fuchsia, not Linux (decided 2026-10-04, reversing the Linux-style VFS
of 2026-09-26). There is no VFS process and no global mount table: each
process has its own namespace, a client-side table from path prefix to
directory channel (fdio's `fdio_ns_t`), filled from its startup handles.
Files are served over ours.io, a hand-written subset of fuchsia.io renamed
into ours's own namespace (2026-10-04), by servers built on one server
library, `system/lib/ioservice`, ours's counterpart of `src/storage/lib/vfs`.

A program's namespace is bound before main (the user's call, 2026-10-05):
ort, a default dependency of every `user_executable()`, calls
`ort_extensions_init()` between reading processargs and main, and fsio
defines it to run `fsio::install()`, as Fuchsia's libc calls fdio's
`__libc_extensions_init`. ort holds an empty weak definition, not a weak
reference, because the loaders' binder resolves only against the vDSO and
cannot leave an undefined weak symbol at 0.

A file may be executed only if the VMO handle its server hands out carries
the Execute right. Only a VMEX holder can add that right; the root marks the
BootFS files under `bin/` at ingest, as component_manager's BootfsSvc does.
The Launcher takes an executable VMO and resolves no names.

A filesystem library such as `system/lib/bootfs` only parses, looks up and
reads flat names; any directory tree lives in the server. Design documents
that describe a VFS process with a mount table, the standalone launcher or
launching by BootFS name predate this decision.

## The composing server (macro-fs, 2026-10-30)

One served tree may hold entries that stand for another server's directory:
`ioservice`'s `NodeKind::Remote` holds a channel, an Open that reaches one is
forwarded there with the unconsumed path remainder, and no per-open state
stays behind (Fuchsia's `RemoteDir` + `Traverse`). A component may declare,
expose and offer a directory capability like a protocol's -- the 2026-10-04
non-goals on remote nodes and component-provided directories are reversed;
the rest of that decision stands (no VFS process, no global mount table,
per-process namespaces). The composing server is `system/service/fshost`,
started by root.cm, which mounts what its manifest uses (`boot` from the
root, `tmp` from memfs) and exposes the tree as `vfs`. Mounts are entries
inserted at tree build; there is no mount syscall. A filesystem with state of
its own speaks ours.io directly (memfs); `ioservice` stays a read-only tree.
A provider answers an Open of its exposed name as the root of what it
exposes, because init's forwarded Open carries that name. Dynamic mounts
(config or admin protocol) are deliberately undecided until a block device
exists to mount.

## Debug switches

Debug-gated code keys off `KERNEL_DEBUG_LEVEL` (enabled when non-zero). No
parallel `OURS_DEBUG`.
