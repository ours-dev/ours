# Layering and interfaces

## kernel/object is userspace's only door

- `kernel/object` holds the objects that serve users: dispatchers, handles,
  rights. Everything in `kernel/kernel` (`task::Thread`) and `kernel/mm`
  (`VmAspace`, `VmArea`, `VmMapping`) serves the kernel itself.
- `kernel/lib/userabi` (userboot bring-up) and `kernel/lib/syscall` touch
  dispatchers only: resolve the handle, check rights, call a dispatcher method.
  Never `task::`, `mm::` or an aspace pointer directly. userboot must be created
  the way a syscall would create a process on userspace's behalf, so each
  dispatcher gets its shape from a real caller.
- One exception, by the user's choice (2026-12-19): the kernel's counters.
  `//kernel/lib/counter_export` builds the two counter VMOs as `mm::VmObject`s,
  as Zircon's counters library does, and userboot wraps them with
  `VmoDispatcher::create()`; `VmoDispatcher` itself knows nothing of counters.
- Rights live on handles, not on objects. Anything that will one day need
  "may this caller do this" (map, start a thread, kill a process) gets its
  entry point on the dispatcher.
- If something cannot be expressed through `kernel/object` yet, the missing
  dispatcher is the work to do. For new syscalls, first identify and plan the
  service objects they need, broadly: objects, interfaces and tests.

## Badges and revocation on handles

A departure from the reference system, which cuts a client off only by closing
the server's end of its channel (user decision, 2026-12-22,
`.agents/tasks/capability-merge/DESIGN.md`).

- A badged mint stamps a handle; duplicates and transfers keep the badge, and
  a badged handle is never badged again. So a revocation is one flag.
- A revoked handle answers `BadHandle` to every use and can still be closed.
  `HandleTable::lookup_locked` refuses it, so a new path is safe by default;
  only paths that take a handle away use `lookup_any_locked`.
- Code that makes a handle from another one must carry the badge
  (`Handle::clone`, `Handle::replace`), never `make_from_existing` on its
  object: that would hand a revoked holder a fresh handle.
- An endpoint holds `Weak` references to the rings that serve it, under its
  own lock. Who sends takes all the open ones in one hold of it, so a service
  that attaches the next worker before it detaches the last is never without.
- The calls made under a badge and not answered yet are on a list in the
  `Badge`. `Badge::revoke()` sets the flag under the list's lock and
  `add_calls()` looks at it there, so no call is added after a revocation.

## Event rings (T-0076, 2027-01-01)

- A ring is `EventRingDispatcher` and nothing beside it: queues, calls, waiters
  and locks are its members, and the object is not used for a second ring.
- A completion that comes later holds an `EventRingReservation` from the day it
  is promised: an interrupt's, a timer's, an answer's. A new source does too.
- A chain, or an entry with handles, is prepared and then committed.
  `prepare()` changes nothing another thread can see; `commit()` holds every
  table concerned, in address order. So a refusal has nothing to put back.
- Lock order: a ring's submission lock, the handle tables', an interrupt's or a
  timer's, a ring's own (never two rings'), a badge's.
- The name of a reply (`ReplyName`) is no handle. Minting, duplicating and
  revoking it answer `AccessDenied`; `uandle_close` ends the call.

## Holders of a dispatcher (T-0075, 2027-01-01)

- The handle count is the number of holders: programs' `Handle`s and the
  kernel's own `KernelHandle`s. `on_zero_handles()` runs at 1 to 0 and nowhere
  else; only the two holder classes move the count.
- `KernelHandle` comes from `Dispatcher::adopt_new()` alone. An `Arc` is a plain
  reference and never becomes a holder by conversion. One more handle to an
  object others hold is `Handle::make_from_existing()`, which refuses an object
  that has lost its last holder, except a task: a job, a process or a thread
  lives on without one.
- A failure path that must not end an object keeps a holder across the attempt.
  It does not take the end back afterwards (`bti_pin`, and the thread that
  delivers an exception, are the models).
- A wait is attached through the `Handle`, and the object asks `is_revoked()`
  under its lock, before its signals.
- A dispatcher's class is its `DispatcherKind`, inside the kernel only. Several
  final classes may share one `ObjectType` and a family base that a lookup can
  name (`InterruptDispatcher`). No table of function pointers beside it.
- A system call resolves its handles before it looks at any argument. What a
  call owes another object once it has succeeded is done in the last step of
  `publish()`: after the value is out, before the handle can be used.

## Channel + Port vs EventRing

Settled division of labor (user decision, 2026-12-25): the two mechanisms are
complementary and do not replace each other. Both share one `HandleTable`, one
`Uandle`/`Rights`/`Badge` model, and the same underlying dispatchers
(`VmoDispatcher`, `InterruptDispatcher`, `TimerDispatcher`).

- **`Channel` + `Port` (`loop`, `ioservice`, `rpc`)** is the control-plane and
  general-service IPC layer: service discovery, component bring-up,
  filesystem/control protocols, exception delivery, pager requests, and
  variable-length peer-to-peer messages (up to 4 KiB + 64 handles) with no
  pinned-page footprint or system-wide ring limit. Do not migrate `init`,
  `loop::Loop`, `ioservice`, or low-rate control services onto `EventRing`.
- **`EventRing` + `Endpoint` (`event_ring_create`, `event_ring_enter`,
  `endpoint_create`, `timer_create`)** is the batched high-rate data-plane and
  async interrupt/timer mechanism: fixed 64-byte SQ/CQ descriptors paired with
  `FrameSlice` VMO zero-copy transfers, single-trap batching of IRQ ack +
  submission + wait, and multi-client fan-in distinguished by handle badges. Do
  not rebuild variable-length channel semantics or general `Port` handle waits
  inside `EventRing`.

## Syscalls only through the vDSO

- No user program contains a `syscall` instruction; the vDSO is the only code
  that traps. The kernel side is finished only when a trap from outside the
  vDSO's code range is refused (Zircon: `VDso::ValidSyscallPC`).
- Programs bind to the vDSO by dynamic linking at load time: PIEs built with
  `//system/user_executable.gni`, relocations resolved by `elfload::Binder`
  (`system/lib/elfload`), which both loaders run: `userabi::launch()` in
  `kernel/lib/userabi/src/userboot.cpp` and `launch::start()` in
  `system/lib/launch`. Never reintroduce a hand-resolved export table.
- There is one vDSO VMO, laid out once by the kernel (`userboot_init()`, like
  Zircon's `VDso::Create()`), and it is mapped by whoever starts the process
  -- `userabi::launch()` for the one program the kernel starts, userboot,
  and the user-space launcher for every other, through `vma_map` on a vDSO
  VMO handle it is given, as Zircon's userboot and process_builder do. Since
  K25 the kernel loads no program but userboot (no `process_spawn_boot`).
  `ProcessDispatcher::create` does not map it. The user chose Zircon's shape
  over "the kernel maps it at process creation" (2026-09-28); never copy the
  vDSO per process.
- The vDSO is mapped by segment, as Zircon maps it: its data read-only, its
  code read and execute. An executable mapping of its VMO must be exactly
  its code segment, sealed, once per address space, and only that is
  registered as the range a `syscall` is accepted from
  (`VmaDispatcher::map()`, Zircon's `VDso::valid_code_mapping()`); any other
  mapping of it is read-only. The kernel reads the code segment from the
  vDSO's own ELF when it lays it out, rather than from build-time constants
  as Zircon does, because here the vDSO is a separate file of the kernel
  package that constants could disagree with; it refuses to boot with a
  vDSO that has a writable segment or not exactly one executable one. The
  vDSO is linked with `-z rodynamic` so that it has neither.
- A `vma_map` or `vma_allocate` that cannot write its result back undoes
  itself by identity: it destroys the object it made, if still linked
  (`VmaDispatcher::undo_map()`, `undo_allocate()`), never its range, which
  another holder of the region may have reused by then. The undo ignores
  seals, since nobody was told of the object, and for the vDSO's code it
  withdraws the registration too (claim and range), so a retry is the first
  mapping again. Zircon keeps the vDSO's code mapped and claimed there
  (`VmMapping::DestroyLocked()` refuses it); departed from on 2026-10-05
  (`docs/changes/261005/object.md`), because a failed call must not cost a
  process its only chance to map its vDSO.
- Adding a syscall means: an entry in
  `system/public/ours/syscalls/<category>.gni` -- the category named for the
  kernel file that defines the call -- and the body of
  `ours::syscall::<name>()` in that kernel file. The vDSO stub, the
  declaration the domain's public header (`<ours/port.hpp>` and friends)
  includes, and the kernel shim are generated from the entry; never write
  them by hand. The call's option words and the limits its callers respect
  live in that same domain header, beside the declarations
  (`MAX_DEBUG_WRITE` in `<ours/debug.hpp>`); `ours/syscall.hpp` holds only
  what crosses domains (`INSTANT_INFINITE`, `MAX_NAME_LEN`).
- Ring-3 code calls the vDSO's entries directly, as `ours::<name>()` from
  `<ours/vdso.hpp>`; there is no wrapper library. Each declaration carries
  an asm label naming the vDSO's symbol, `ours_<name>`, so the C++ name is
  in namespace `ours` and the symbol stays a plain C name (the user's call,
  2026-10-03; Zircon's C API has `zx_<name>` for both). `//system/lib/ou`,
  one forwarding function per call, was removed on 2026-10-03 (the user's
  call: the vDSO's entries are already the user-level API, and a layer that
  only forwards is one more copy of each contract to keep true). Do not
  reintroduce one without a concrete need; a typed-handle layer in the shape
  of Zircon's `lib/zx` was planned and deferred for the same reason. A
  program prints with `ort::debug_line` (`<ort/debug.hpp>`, in the ours
  runtime, `//system/lib/ort`).
- A handle as a program holds it is `ours::Uandle`, a coined word ("u" for
  the user side, and "handle"): a scoped enum over u32 with
  `Uandle::Invalid`, so that it cannot be mixed with an integer. The
  kernel's table entry it names is `object::Handle`. A system call has both
  in view at once, so they are never spelled alike (the user's call,
  2026-10-03; it was `HandleValue`, an alias of u32). Zircon: `zx_handle_t`
  and `Handle`.
- The address-region object is **Vma** at every layer: `VmaDispatcher`,
  `ours::vma_*`, `HandleType::VmaRoot`, `ObjectType::Vma`, after
  `mm::VmArea` -- not Zircon's "Vmar" (the user's call, 2026-09-28, after a
  rename to Vmar was reverted). Values stay Zircon's.
- The kernel handler for `ours::<name>` (symbol `ours_<name>`) is
  `ours::syscall::<name>`, with no `sys_` prefix: Zircon needs `sys_`
  because its handlers share the global namespace, and here the namespace
  already says it (the user's call, 2026-09-28). Internal handlers in
  `table.cpp` follow suit.

## system/lib versus kernel/lib/k*

`system/lib/<name>` is the generic framework and stays free of kernel headers
so userspace can use it; `kernel/lib/k<name>` is the kernel's specialisation
(per-CPU state, scheduler, interrupt and preemption control). `concurrent` and
`kconcurrent` are the model, mirroring Zircon's `system/ulib/concurrent` and
`kernel/lib/kconcurrent`. Decide placement by dependency, not by which
directory is closer to the caller.

## Reusing other code

- Use a library only through what it offers its callers, never its internal
  machinery (the case that set this: `CpuLocal::Pinned` hooking into
  `lockdep::StateSaver`). If reuse would need internals, write the small piece
  locally and say in a comment why.
- Don't hand-roll what `eftl`, `ustl` and friends already provide. There is no
  Boost; `ustl` provides the containers.
- A shared primitive with a known defect is still the one to use: report the
  defect in the running review document and keep the standard spelling; never
  write a local `LockGuard` or other fork. (The case that set this: an
  `IrqSave` guard that did not disable interrupts, since fixed in the shared
  code, which is the point.)
- Every new third-party library needs the user's approval first;
  `vendor-import` is how an approved one is added. GN calls `obit` directly; do
  not write a parallel script to reimplement or diff-test it.

## Trust boundaries

Decide what crosses a boundary with an explicit allow/deny list, defaulting to
deny, generated from GN metadata on the producing targets. Never a rule that
special-cases the one item known to be sensitive today.

## Sequencing a feature

Get a slice running end to end before guaranteeing its semantics, but the
running path must go through the real, if minimal, interfaces of the layers
below. Routing around a missing interface with a different existing one (say,
`vmo_read` because `vma_map` does not exist yet) is a stand-in too: propose
adding the missing syscall first.
