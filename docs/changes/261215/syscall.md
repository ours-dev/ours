# syscall changes

## vmo_op_range: a program frees a VMO's pages with Decommit (2026-12-15)

**Files**
- `system/public/ours/syscalls/vmo.gni` — the `vmo_op_range` entry
- `system/public/ours/vmo.hpp` — `VmoOp`
- `kernel/lib/syscall/src/vmo.cpp` — `syscall::vmo_op_range()`
- `kernel/object/vmo_dispatcher.cpp`, `kernel/object/include/ours/object/vmo_dispatcher.hpp` — `VmoDispatcher::op_range()`
- `system/app/shell/shell_tests.cpp` — `check_vmo_op_range()`
- `docs/design/260923/userspace-interface.md` — the row for the call

**Symptom**
`VmObject::decommit()` could be called inside the kernel and by no program, so a malloc could not give memory back while it kept its VMO.

**Cause**
The call was in the userspace design (section 2.3) and was never built.

**Change**
`vmo_op_range(vmo, op, offset, size)`. The handle is resolved with Right Write first, so BadHandle, BadType and AccessDenied come ahead of every argument error. `VmoDispatcher::op_range()` then decodes `op`: Decommit goes to `VmObject::decommit()`, Commit and Zero are NotSupported, and anything else, 0 included, is InvArgs. The call has four arguments, not the design's six: none of the three operations reads or writes a buffer, and the generator cannot declare a buffer without a direction. The design's row says so.

**Reference**
Zircon `zx_vmo_op_range()` with `ZX_VMO_OP_DECOMMIT`, whose handler requires `ZX_RIGHT_WRITE`.

**Verification**
The shell's `check_vmo_op_range()` on dbg: the handle's three refusals, Commit and Zero, op 0 and an unknown op, a decommit of two pages of a 4-page VMO read back through `vmo_read` and through the mapping (zero there, as written elsewhere), a store through the mapping afterwards, OutOfRange for a range past the end, a far offset and a size that wraps, InvArgs for an offset and for a size off a page, an empty range, a slice's window, NotSupported for a snapshotted VMO and for its snapshot and Ok again once the snapshot is closed, and the read-only BootFS refused. dbg 47 passed.

**Deliberately not done**
- Commit and Zero.
- A `buffer` for an operation that needs one.

**How it was found**
The next step of the decommit task (`.agents/tasks/vmo-decommit/`), after the kernel part.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does a handle without Write answer AccessDenied even for a range that is out of bounds?
- Why is a snapshotted VMO NotSupported and not Ok with its pages kept?
- What does a program see through a mapping of a range after it is decommitted, and why is that not a fault?
