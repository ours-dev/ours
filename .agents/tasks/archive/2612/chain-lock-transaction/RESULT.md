# chain-lock-transaction: every chain lock is taken in a transaction, as in Zircon

**Date**: 2026-12-23

## Delivered

On `feat/chain-lock-transaction`, not merged:

- `e1ac3962c` the first lock of a walk waits for any holder.
- `6331e711b` transactions and the guard in `system/lib/concurrent`.
- `d84608dde` `kconcurrent` runs the retry.
- `31b073adb` walks that do not park are transactions.
- `8c195f1f5` a transaction crosses a context switch.
- `71427643a` a `Guard` on a chain lock is a transaction.
- The commit with this file: a chain lock takes its token from the transaction and counts itself there.

The design is `docs/design/261222/chain-lock-transaction.md`.

## Verification

- `./ours test`, both images: host tests 199 passed, `ktest` 181 passed, 41 skipped.
- `ktest sel=all` with 8 CPUs: 181 passed; 2 CPUs: 176; 1 CPU: 138; none failed. 12 boots with 4 CPUs passed. The lock, PI, mutex and wait queue tests passed 8 times in a row.
- Not measured: hardware, and the cost of the per-CPU reads and writes.

## Deviations from the design

- Between steps 5 and 6 the incoming thread's PI lock was not counted; step 7 counts it, as designed.
- `ChainLockTestAccess` also draws tokens, for a test's second holder, since the generator is private.

## Found along the way

- `scripts/`: the eyesight check's `--changed` read more than the changed files (fixed, `2fc91db98`).
- Exit does not call `disown_all_queues()`: `docs/repairs/261215/kernel-sync.md` item 3.

## Not done

- The non-goals of `DESIGN.md`: the conflict id, contention tracing, the thread-safety capability of a transaction.
- `docs/repairs/261215/kernel-sync.md` item 2, the shared token counter.
