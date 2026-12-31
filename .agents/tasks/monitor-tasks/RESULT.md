# monitor-tasks: the monitor's page shows the builds, the tests and the queue

**Date**: 2026-12-31

## Delivered
- One commit on `feat/monitor-page`, the one that adds this file. Not merged.
- **Records**: `tools/ours/common/jobs.py` (a file of events for each command), `common/records.py` (files a process holds locked, taken out of `emu/instances.py`), `host_gate.holders()` and `host_gate.waiting_builds()`.
- **Who records**: `./ours build`, `test`, `check`, `commit`, `coverage` and `package` (their build), and the host tests that `./ours test --profile asan` and its siblings run through ninja.
- **The page**: `GET /tasks` (`tools/ours/monitor/tasks.py`) and the tab 任务.

## Verification
- **Tests**: `./ours commit` without a message, which commits nothing: check, all tool tests (759, 2 skipped), 242 host tests; the boots and kernel tests were skipped as passed by the run below. After that a test and a fix for Ctrl-C were added; all 759 tool tests passed again. `npm test` 30/30.
- **`./ours test --all --force`, record against output**: build 5.5 s and 5.5 s, 242 host tests in 6.2 s and 6.2 s, 315 kernel tests passed in 58.5 s and 58.5 s, debugger 10.4 s and 10.4 s. The boots are 8.1 s and 7.7 s in the record, from QEMU's start to its end; the output says when the shell finished, 6.8 s and 6.1 s.
- **The queue**: a build started one second later showed as waiting for the build slot, got it when the first build ended, and `test` showed as waiting between its build and its host tests, as `common/host_gate.py` has it.
- **A command that ended badly**: a build killed with `SIGKILL` showed as cut short at its build, and left nothing waiting; `./ours test 'Nope.*'` showed as not passed.
- **Commands inside commands**: `./ours commit` was one job with the stages of the `check` and `test` it ran, all planned from its start; `./ours test --profile asan` showed the host tests that ninja ran.
- **The page in a browser**: 1360 wide in light and dark, 390 wide in light, no horizontal overflow, no console errors of the page. One answer of `/tasks` takes about 2 ms.
- **Not checked**: two worktrees with this change at once, `--profile verify` with its several boots, a screen reader, Linux.

## Deviations from the design
None

## Found along the way
None

## Not done
- **Other worktrees**: until this is merged, a command of a worktree without it shows only as the holder of a slot, with no stages, and does not show while it waits for the build slot. A wait for QEMU shows in every worktree.
- **`./ours ktest`, `fuzz` and `coverage host`** on their own keep no record; they show as holders of a slot.
- **Without an emulator**: `./ours monitor` needs one to start, so the tab does too.
