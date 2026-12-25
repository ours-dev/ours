# syscall changes

## The userspace calls on a Uandle are named uandle_* (2026-12-22)

**Files**
- `system/public/ours/syscalls/{handle,event_ring}.gni` — `handle_close`, `handle_duplicate`, `handle_mint` and `handle_revoke` are `uandle_close`, `uandle_duplicate`, `uandle_mint` and `uandle_revoke`; the call numbers do not move
- `system/public/ours/process_args.hpp` — `handle_info`, `handle_info_type`, `handle_info_arg` and `ProcArgs::handle_info_off` take the same prefix
- `kernel/lib/syscall`, `system/`, `examples/`, `benches/`, `docs/guide`, `docs/design`, `docs/repairs` — every use, 99 files, one line for one line

**Symptom**
None.

**Cause**
The interface's type is `Uandle`, but the calls that act on it were still named after a handle, so a reader met two words for one thing.

**Change**
A rename and nothing else:

```cpp
auto _ = ours::handle_close(vmo);
auto _ = ours::uandle_close(vmo);
```

Not renamed, because they are not `ours::handle_*`: `HandleType`, `event_ring::HandleTransferDesc` and its `HandleTransfer` payload mode, the header `ours/handle.hpp`, and the kernel's own `HandleTable`.

**Reference**
None, this project's own naming.

**Verification**
`boot_check.py`: dbg 50 passed, 5 skipped, 0 failed; rel 48 passed, 8 skipped, 0 failed, 7/7 required; host tests 189 passed; KTEST 152 passed, 0 failed, 17 skipped.

**Deliberately not done**
The records of past changes, performance reports and task documents keep the names they were written with.

**How it was found**
None.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why do the call numbers not move when a call is renamed here?
2. Which kernel object is still called a handle, and who can see it?
3. Why does the rename change no line length?
