# btreefs changes

## Title: btreefs keeps sixteen connections, so a closed connection the Loop has not reached yet no longer takes the last row (2026-12-17)

**Files**
- `system/service/btreefs/btreefs.cpp` — `MAX_CONNECTIONS` 8 to 16, with the reason beside it
- `docs/repairs/261215/btreefs.md` — deleted, its one item is this change

**Symptom**
`SMP=1 DISK=<plain GPT disk> python3 .agents/skills/verify/scripts/boot_check.py --only rel --no-tests` reached the end of the boot in about 5 s and failed three `routing_checks` lines, 3 of 3 boots: `/disk rmdir = NoResource (expected Ok)`, `/disk unlink twice = NoResource (expected NotFound)` and `/disk listing: an unlinked entry is still named`. The same boot with two, three or four CPUs passed.

**Cause**
The table was at its limit on every machine and one row past it on one CPU. A trace of `allocate()` and `forget()` over the whole boot gave the rows in use at each moment:
- Seven rows stay in use through the `/disk` checks: row 0, the outgoing directory, and six held open by the root's users (the trace names rows, not the clients behind them).
- Every operation that goes through the namespace, `fsio::unlink()` for one, opens one more row for the parent directory and gives it back when its client closes the channel. The eighth row is that one.
- On four CPUs the peak was 8 live rows and no Open was ever refused: the one transient row was always freed before the next Open came. On one CPU the peak was 9, and the Open that needed the ninth was answered `NoResource`.

Why the row was not freed in time: the Loop arms a slot's wait only after the slot's callback has returned, so a closed peer is seen as a packet queued at that moment, behind everything already queued. On one CPU the reply the callback wrote wakes the client, which runs at the next preemption point, closes the channel, and sends its next Open through the namespace, whose forward is queued on the root's slot, before the Loop has armed the closed row's slot. The Open is then served first and finds the row of the connection that was closed before it was sent.

The repair item guessed the rows were "closed connections not yet processed", which is right about the 9th row and wrong about the other seven: a first probe that printed every row's state when the table was full found seven peers still open and one closed.

**Change**
The table holds 16 connections:

```cpp
// before
constexpr auto MAX_CONNECTIONS = usize{8};
// after, with the reason in the comment above it
constexpr auto MAX_CONNECTIONS = usize{16};
```

`SLOTS` follows (`MAX_CONNECTIONS + 1`, checked against `PORT_MAX_OBSERVERS`). With 16 rows the trace peaks at 9 on one CPU and 8 on four, and no Open is refused on either.

Two other ways were tried or ruled out:
- Free the row in the callback when the client's end is already closed and nothing is left to read (a poll with a zero timeout after serving the last request). It failed 3 of 3 as before. The trace showed why: the poll is a system call, and the system call's return is where the client gets the CPU, so the client closes and sends its Open after the poll has answered "still open" and before the Loop arms the slot. The window is in the Loop, after the last instruction a callback runs.
- The repair item's recommended option, running the pending close events once and retrying when the table is full: the Loop's contract has a callback never call `run()`, so it cannot be done from the place that finds the table full.

**Reference**
None, this project's own design. The cause rests on the Loop's contract in `system/lib/loop/include/loop/loop.hpp`: a slot's wait is armed after the callback returns, and a packet queues behind the packets already queued.

**Verification**
- Before: `SMP=1` with a plain GPT disk, rel, failed 3 of 3 with the three lines above, and with the zero-timeout poll added.
- After: the same boot passes 3 of 3 (dbg and rel, 7/7 required). One VG disk, two VG disks, no disk: pass. The zero-filled disk still fails with `disk checks not run`, as intended. `SMP=2` with the GPT disk: pass.
- Full `boot_check` with the GPT disk on four CPUs: dbg 48 passed, rel 7/7, host-tests 186, ktest 134 passed, 0 failed, 17 skipped.
- clang-tidy on `btreefs.cpp`: no diagnostic.
- Not measured: how many rows a real workload holds. A client that keeps more than eight files or directories open is refused with `NoResource` at its Open, as before; sixteen only moves where.

**Deliberately not done**
- Freeing a row ahead of the Loop. The row can be freed, but the slot still fires later for the old channel, and the callback then frees whatever row of that index is in use by then, which may be a new connection. It needs the callback to know the slot's generation, which the Loop keeps to itself.
- Sizing the table from what the manifest grants (`docs/design/260924/userspace-filesystem.md` budgets init's pool per grant, 16 connections each, which is not this table).
- The `DIAG rights` and `DIAG open flags` prints in `btreefs.cpp`, which are older than this change and not part of it.

**How it was found**
It surfaced once the console read stopped spinning (`kernel-platform.md`, 2026-12-16), which let a one-CPU boot with a disk reach the checks at all. A probe that printed each row's state at the refusal disproved the repair item's guess; a trace of every `allocate()` and `forget()`, read against the same boot on four CPUs, showed the table at 8 of 8 on both and the one extra Open on one CPU.

**The user's prediction**
None.

**Three questions you should be able to answer**
- A client closes a channel and then sends an Open, so why can btreefs serve the Open before it learns of the close?
- Why does a boot on four CPUs that never refuses an Open still show the table was at its limit?
- Why can a callback not free its own row early to make the Open fit, and what would it have to know?

## Title: btreefs derives its connection table from the handle and observer limits: 256 rows, as a stop-gap (2026-12-17)

**Files**
- `system/service/btreefs/btreefs.cpp` — `CONNECTION_CEILING`, `MAX_CONNECTIONS` as a quarter of it, and a check against the handle limit
- `docs/repairs/261217/btreefs.md` — new, the root cause this change does not fix

**Symptom**
A client that holds many connections at once is refused at its Open. With the 16 rows of the entry above, a probe that held 40 connections to one file at once on one CPU had 12 of them answered; the other 28 got `NoResource` at their first use. The probe was temporary and is not in the tree.

**Cause**
The pool is fixed and refuses at its ceiling, and 16 was a number read off one trace, tied to nothing: any client that holds more than the table has rows meets the same refusal, and so does a table that has to cover several clients. A bigger table moves the ceiling and does not remove it, so what bounds it is what a connection costs: one handle and one port observer in btreefs, and a process has 1024 of each (`HANDLE_MAX_PER_PROCESS`, `PORT_MAX_OBSERVERS`).

This is the first of two causes, the one a number can reach. The other, that a row is still counted as in use after its client has closed it until the Loop gets to the closing event, is not touched by any size and is the item in `docs/repairs/261217/btreefs.md`.

**Change**
The size comes from the limits it has to respect, not from a literal:

```cpp
// before
constexpr auto MAX_CONNECTIONS = usize{16};
// after
constexpr auto CONNECTION_CEILING =
    usize{std::min(ours::HANDLE_MAX_PER_PROCESS, ours::PORT_MAX_OBSERVERS)};
constexpr auto MAX_CONNECTIONS = CONNECTION_CEILING / 4;
static_assert(SLOTS <= ours::HANDLE_MAX_PER_PROCESS);
```

That is 256 rows. A quarter of the ceiling leaves the rest to btreefs's own handles (the Loop's port, the block service's channel, the namespace) and to growth. The quarter is the one judgment left in the number; the user chose 256 against 128 (init's connection pool) and 512 (half the ceiling). A row is 88 bytes measured (`Connection` 48, `Binding` 16, `Slot` 24), so the table is about 22 KiB of static storage.

This is a stop-gap in the sense of the rule in `CLAUDE.md`: it moves the point where an Open is refused and does not change what a refusal means.

**Reference**
None, this project's own design. The refusal of an Open past the pool is the design's (`docs/design/260924/userspace-filesystem.md`, the pool budget); the way the limits are written follows `system/service/init/pools.hpp`.

**Verification**
- A temporary probe that held 40 connections on one CPU: 12 answered with 16 rows, 40 answered with 256.
- Full `boot_check` with the GPT disk on four CPUs: dbg 48 passed, rel 7/7, host-tests 186, ktest 135 passed, 0 failed, 17 skipped.
- `SMP=1` with the GPT disk, 3 of 3 boots: pass. One VG disk, two VG disks, no disk: pass. The zero-filled disk still fails with `disk checks not run`, as intended. `SMP=2` with the GPT disk: pass.
- clang-tidy and the format check on `btreefs.cpp`: clean.
- Not measured: the cost of `allocate()`, which scans the table linearly, with 256 rows; and any real workload's number of connections.

**Deliberately not done**
- The root cause (above). A size cannot reach it; the repair item lists how it could be.
- A permanent test that holds more connections than the old table had; the probe was temporary.
- The same size for fshost, whose table is also 8 (`fshost.cpp`); whether it can meet the same refusal was not looked at.

**How it was found**
The user's reading of the entry above: with 16 rows, holding 15 would meet the same refusal, so the number should be set once and from a reason. The limits and the other servers' sizes were looked up, the row measured with a compile-time probe, and the three candidate sizes put to the user, who chose 256 and asked that it not be a bare literal. The user then pointed out that the work had gone to making the table fit instead of asking why a refusal was possible at all, which became the rule in `CLAUDE.md` and `AGENTS.md` and the repair item.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why can no table size make "hold N, then Open the N+1th" succeed, and what is the largest size this process could ever have?
- Which part of 256 is a limit of the system and which part is a judgment?
- Why does a bigger table leave the second cause untouched?
