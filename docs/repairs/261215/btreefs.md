# btreefs outstanding repairs

## 1. On one CPU btreefs refuses an Open with NoResource while connections the client has already closed still hold their rows

**Severity**
Medium: only a one-CPU machine, and only once the console read no longer starves it (`kernel-platform.md`, item 1); the checks that fail are the ones `routing_checks` runs on `/disk`.

**Symptom**
With a temporary `Thread::Current::yield()` in the console read loop, `SMP=1 DISK=<plain GPT disk> ... --only rel` reaches the end of the boot and fails three checks: `/disk rmdir = NoResource (expected Ok)`, `/disk unlink twice = NoResource (expected NotFound)` and `/disk listing: an unlinked entry is still named`. The same boot with `SMP=2`, `SMP=3` and `SMP=4` passes.

**Cause**
Not measured, the likely one. btreefs keeps `MAX_CONNECTIONS = 8` rows (`btreefs.cpp`); `open_below_dir_bind()` and the Clone path answer `NoResource` when `allocate()` finds none free. A row is given back when btreefs sees the client's end close, which is an event of the same loop that serves requests. `check_disk()` holds several handles at once (the root, the directory, the openat handle) and closes each as it finishes, then sends the next Open on a new channel. With more than one CPU btreefs has usually run the close events by then; with one CPU the closes can still be queued behind the request, so the table can be full of rows whose peer is already gone. Counting the `BIND` lines that precede the first failure against the closes would show it.

**Change**
Options, with the first recommended:
- When `allocate()` finds the table full, run the pending close events once and try again before refusing. The refusal then means eight connections that are really open.
- Raise `MAX_CONNECTIONS`. It moves the limit and leaves the ordering.
Ruled out: a retry in the client, which would make every client of the filesystem carry a delay for the filesystem's bookkeeping.

**Reference**
None, this project's own design.

**Acceptance**
After `kernel-platform.md` item 1 is fixed, `SMP=1 DISK=<plain GPT disk> python3 .agents/skills/verify/scripts/boot_check.py --out out/<dir> --no-tests --only rel` passes with 7/7 required, and the full check on four CPUs is unchanged.
