# Layering, objects, IPC, and syscall ADRs

Settled architectural decisions for `kernel/object`, `kernel/lib/syscall`,
`kernel/lib/userabi`, vDSO, and cross-layer dependencies. Lock hierarchy is
summarized in [contexts-and-locking.md](contexts-and-locking.md).

## ADR-L1: `kernel/object` is userspace's sole door

- **Invariant:** `kernel/lib/syscall` and `kernel/lib/userabi` interact with
  dispatchers only: resolve handle, check rights, invoke dispatcher method.
  Never call `task::`, `mm::`, or `VmAspace` directly from syscall or userabi.
  Rights live on handles, never on core kernel objects.
- **Exception (2026-12-19):** `//kernel/lib/counter_export` constructs counter
  `mm::VmObject`s and userboot wraps them via `VmoDispatcher::create()`, so
  `VmoDispatcher` stays ignorant of counters.
- **Why:** Forces userboot and every syscall to shape real dispatcher
  contracts; if an operation cannot be expressed through `kernel/object`, the
  missing dispatcher is the work to build first.

## ADR-L2: Badged handles and capability revocation (2026-12-22)

- **Decision:** A badged mint stamps a handle; duplicates and transfers inherit
  the badge, and a badged handle cannot be re-badged. Revocation flips one flag
  under the `Badge`'s pending-call lock.
- **Invariants:**
  - `HandleTable::lookup_locked()` rejects revoked handles with `BadHandle` by
    default; only removal/close paths use `lookup_any_locked()`.
  - Handle derivation (`Handle::clone`, `Handle::replace`) must propagate the
    badge — never mint a fresh unbadged handle via `make_from_existing()` on an
    object held through a badged handle.
  - Endpoints hold `Weak` references to serving rings under the endpoint lock
    so worker hand-off has zero service gap.
  - `Badge::revoke()` sets the flag under the pending-call list lock, checked
    by `add_calls()` under the same lock so no call attaches post-revocation.
- **Rejected alternative:** Zircon's model of revoking clients only by closing
  the server's channel endpoint.
- **Design:** `.agents/tasks/capability-merge/DESIGN.md`.

## ADR-L3: Dispatcher holders and `on_zero_handles()` (2027-01-01)

- **Invariants:**
  - Only `Handle` (userspace) and `KernelHandle` (kernel) move a dispatcher's
    handle count; `Arc<Dispatcher>` is a plain pointer and never converts to a
    holder. `KernelHandle` comes from `Dispatcher::adopt_new()` alone.
  - `on_zero_handles()` fires strictly on the `1 -> 0` transition.
  - `Handle::make_from_existing()` refuses objects whose handle count reached
    `0`, except tasks (jobs, processes, threads may outlive their handles).
  - Failure paths that must keep an object alive across an attempt hold a
    `KernelHandle` rather than trying to undo teardown afterwards.
  - Waits attach through `Handle` and check `is_revoked()` under the object
    lock before checking signals.
  - Syscalls resolve handles before reading user arguments; post-success
    publications run in `publish()` after the result is out and before the new
    handle becomes usable.
  - `DispatcherKind` identifies concrete final classes inside the kernel;
    multiple final classes may share one `ObjectType` and family base
    (`InterruptDispatcher`) with no side function-pointer table.

## ADR-L4: Control-plane (`Channel` + `Port`) vs data-plane (`EventRing`) (2026-12-25)

- **Decision:** Keep both IPC mechanisms as complementary layers sharing one
  `HandleTable`, `Uandle`, `Rights`, and `Badge` model.
  - **`Channel` + `Port`:** control plane and general services (discovery,
    component bring-up, `ours.io` filesystems, exceptions, pager requests,
    variable-length messages up to 4 KiB + 64 handles) with zero pinned-page
    footprint.
  - **`EventRing` + `Endpoint`:** high-rate batched data plane and async
    IRQ/timer delivery (fixed 64-byte SQ/CQ descriptors, zero-copy `FrameSlice`
    transfers, single-trap ack+submit+wait, badged fan-in).
- **EventRing invariants (2027-01-01):**
  - `EventRingDispatcher` owns its queues, calls, waiters, and locks directly.
  - Async completions hold an `EventRingReservation` from the time they are
    promised (zero allocation on completion).
  - Multi-entry chains and handle transfers use `prepare()` (no shared
    mutation) followed by `commit()` (locks all handle tables in ascending
    address order).
  - `ReplyName` is not a handle: mint/duplicate/revoke return `AccessDenied`;
    `uandle_close` ends the call.

## ADR-L5: vDSO as the sole syscall boundary

- **Invariants:**
  - User programs contain no `syscall` instruction; the kernel validates traps
    against the process's registered vDSO code range (`VDso::ValidSyscallPC`).
  - One kernel-owned vDSO VMO is laid out once (`userboot_init()`) by parsing
    the vDSO ELF (must have zero writable segments and exactly one executable
    segment, linked `-z rodynamic`). Whoever launches a process maps it via
    `vma_map` (data RO, code RX + sealed, once per aspace); the kernel never
    loads any program besides userboot.
  - Dynamic linking via `elfload::Binder` binds user PIEs directly to vDSO C
    symbols (`ours_<name>`, declared as `ours::<name>()` in `<ours/vdso.hpp>`).
    No forwarding wrapper library (`//system/lib/ou` was removed 2026-10-03).
  - Syscalls are declared once in `system/public/ours/syscalls/<category>.gni`
    (generating vDSO stubs, public declarations, and kernel shims) and
    implemented as `ours::syscall::<name>()` without a `sys_` prefix.
  - **Undo-by-identity (departure from Zircon, 2026-10-05):** if `vma_map` or
    `vma_allocate` fails writing its result back, it destroys only the created
    object (ignoring seals) and releases any vDSO code claim so a failed first
    call does not permanently lock a process out of mapping its vDSO
    (`docs/changes/261005/object.md`).

## ADR-L6: Library layering and trust boundaries

- **`system/lib/<name>` vs `kernel/lib/k<name>`:** generic kernel-header-free
  frameworks live under `system/lib/` so userspace shares them; kernel
  specialisations live under `kernel/lib/k*` (e.g. `concurrent` /
  `kconcurrent`). Decide placement strictly by dependency direction.
- **Public-API-only reuse:** never hook into another library's internal
  machinery; if reuse needs internals, keep a small local helper or extend the
  library's public contract.
- **Default-deny trust boundaries:** express cross-boundary allowlists via GN
  metadata on producing targets rather than ad-hoc special cases.
- **End-to-end slicing:** build minimal real interfaces across layers rather
  than routing around a missing syscall with an unrelated one.
