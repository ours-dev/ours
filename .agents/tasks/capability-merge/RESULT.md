# capability-merge: unified kernel capability system on object::HandleTable

**Date**: 2026-12-25

## Delivered

Unified the kernel's two capability systems (`ecs_cap::CapTable` inside `EventBroker` and `object::HandleTable`) into `object::HandleTable` alone across `exp/refactor.channel-only`:

- **Step 2b** (`1b374269`): Made `EventRing` a real kernel object (`object::EventRingDispatcher`, `ObjectType::EventRing = 65`), redirected `HandleTable::mint()` to its built-in `EndpointDispatcher` via `Dispatcher::mint_target()` while `duplicate()` preserves the receiving handle (D2), enforced `Status::InvArgs` on unbadged ring revoke (D7), and removed ring VMO import (D8).
- **Step 3** (`be235526`): Removed `FrameObject` and VMO import (`import_vmo`, `register_frame_vmo`, `resolve_frame_vmo`, `m_frames`, `m_frame_vmos`); `FrameSlice` now takes real `VmoDispatcher` handles directly and yields mappable read-only duplicates; `HandleTransfer` `Move` uses `HandleTable::remove_for_transfer()` with atomic rollback.
- **Step 4a** (`064a06df`): Added opaque `InterruptDispatcher::RingSink` binding (`bind_ring`/`unbind_ring`) directly on `object::InterruptDispatcher`, deleted `HwToken` completely from `EventBroker` and `event_source_create`, and migrated `ddk::irq::take` (`virtio-blk`), `routing_checks`, `shell_tests` (`kv_vault`), `event_ring_test`, and `ipc_bench` to `ours::interrupt_create`.
- **Step 4b** (`975d54f3`): Added `object::TimerDispatcher` (`ObjectType::Timer = 66`) wrapping `time::Timer` with opaque `RingSink` delivery and `Signals::Signaled` assertion, deleted `TimerToken` and `SignalToken` completely from `EventBroker` and `event_source_create`, and switched `shell_tests` child-exit observation to `object_wait_one`.
- **Step 5** (pending commit on `exp/refactor.channel-only`): Deleted all remaining `CapTable`, `DomainCapSpace`, `QuotaLedger`, `MAX_DOMAINS = 64`, `0b01` `is_cap_uandle`, and `ecs_cap` dependencies from `EventBroker`, `cap_uandle.hpp`, `kernel/lib/event_ring_k/BUILD.gn`, and `kernel/lib/syscall/src/{handle,process,event_ring}.cpp`; deleted `ProcessDispatcher::sandbox_token()`, `set_sandbox_teardown_hook()`, and `start_with_raw_arg1()`; stored the receiving `ustl::Arc<object::HandleTable>` directly on `RingRuntime` and added `EventRing.MoreThanSixtyFourTablesCanUseEventRings`.

## Verification

Full verification run after Step 5 (`./ours check --out out/bringup.x86 && ./ours test --all --out out/bringup.x86`):

- `./ours check`: `format-cpp`, `format-gn`, `lint-docs`, `comments`, `tidy` (9 files) — all **PASS**.
- `dbg` QEMU boot: **PASS** (51 passed, 5 skipped, 0 failed, 0 error lines).
- `rel` QEMU boot: **PASS** (49 passed, 8 skipped, 0 failed, 8/8 required, 0 error lines, including `virtio-blk`, `routing_checks`, and `kv_vault`).
- `host-tests`: **PASS** (209 passed, 0 failed, 5.8s).
- Full `ktest`: **PASS** (246 passed, 0 failed, 42 skipped, 44.0s), including `EventRing.MoreThanSixtyFourTablesCanUseEventRings`, `EventRing.TimerDispatcherAndAtomicSqeChain`, `EventRing.InterruptDispatcherRingBindingExcludesPortAndReleasesCredit`, and `HandleRevoke`.
- `ipc.bench`: builds cleanly; post-merge emulator/hardware benchmark numbers not measured in this pass.

## Deviations from the design

- `SignalToken` was deleted directly in Step 4b rather than kept behind a temporary wrapper, because no driver or service depended on it and `shell_tests` already used `object_wait_one` for child process termination.
- `event_source_create(Uandle::Invalid, EVENT_SOURCE_TIMER, ...)` was kept as the timer creation entry point creating `TimerDispatcher` directly in `HandleTable` (without touching `EventBroker`), avoiding an unrelated syscall ABI break during this merge.

## Found along the way

- Added module-scoped `ktest` and cross-worktree artifact-hash test skipping on `feat/scoped-verify` (merged into `baseline/20260824` at `70c57d1f` and into `exp/refactor.channel-only` at `b1cd8fc8`).
- Hardened `EventRingDispatcher::~EventRingDispatcher()` with an idempotent `teardown_once()` guard so a ring destroyed before handle insertion still releases its broker slot and receiving `HandleTable` reference.

## Not done

- Post-merge `ipc.bench` measurement pass (compare against pre-merge numbers).
- Host-side `system/lib/event_ring/include/event_ring/router.hpp` and `kernel/lib/ecs_cap/` host tests remain for host-only simulation (open question in `DESIGN.md`).
- Replacing `event_source_create(..., EVENT_SOURCE_TIMER, ...)` with a dedicated `timer_create` syscall if/when a userspace timer API is finalized.
- Archiving `.agents/tasks/capability-merge/` and merging `exp/refactor.channel-only` back into `baseline/20260824` (awaiting user decision).
