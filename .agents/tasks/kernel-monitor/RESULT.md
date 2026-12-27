# kernel-monitor: ./ours monitor draws a running kernel's counters in a browser

**Date**: 2026-12-26

## Delivered
One commit on `baseline/20260824`, `feat(tools): add ./ours monitor`.

- `tools/ours/monitor/`: reading (`model.py`), sampling and HTTP (`serve.py`), the command
  (`run.py`), the page (`page.html`). Registered as `./ours monitor`.
- `./ours emu start` gives each machine a QMP socket and records it (`emu show` prints it).
- The QMP client moved from `emu/device.py` to `emu/qmp.py` and raises `QmpError`.
- No kernel change.

## Verification
- All tool tests: 572 ran, 2 skipped (T-0009). New: `test_monitor.py` (14) and three tests in
  `test_emu.py`.
- On `kernel.dev.obi`, 4 CPUs: 8 runs of `syscall_contract` showed as exactly 8
  `dispatcher.process.create` and `.destroy` when the drawn rates are summed over time.
- `emu add-disk list` answered while the monitor was attached. A copy of `test_qemu_device.py`
  with its paths corrected passed 2 of 2 against the moved client.
- After `emu stop` the page says the machine cannot be read and keeps the points.
- Page looked at in the built-in browser, dark and light; no console errors.
- Not measured: more than 8 CPUs (the folded line), the `dbg` image, what sampling costs the guest.

## Deviations from the design
The design first named an end-to-end check that repeats the comparison with the guest's `stats`; no
automated end-to-end check was written, and the one run was by hand (the 8 runs above).

## Found along the way
- T-0008: a comment in `emu/debug.py` pairs the dev images with the wrong kernel binaries.
- T-0009: `test_qemu_device.py` is always skipped.
- T-0010: `sync.spinlock.num_held` is flagged Monotonic but goes down.

## Not done
- A timeline of threads on CPUs, deferred by the user (DESIGN.md, non-goals).
- With KASLR on, the slide is not the constant the monitor uses (DESIGN.md, open questions).
