# kernel-monitor: ./ours monitor draws a running kernel's counters in a browser

**Date**: 2026-12-26

## Delivered
First commit on `baseline/20260824`, `feat(tools): add ./ours monitor`:

- `tools/ours/monitor/`: reading (`model.py`), sampling and HTTP (`serve.py`), the command
  (`run.py`), the page (`page.html`). Registered as `./ours monitor`.
- `./ours emu start` gives each machine a QMP socket and records it (`emu show` prints it).
- The QMP client moved from `emu/device.py` to `emu/qmp.py` and raises `QmpError`.
- No kernel change in that commit.

Kernel counters, 7b15a6c66 and 44d7e074e:

- Four kernel counters (DESIGN.md, Kernel counters): 54 in the release image.
  `Scheduler::num_switches()` reads the new one; `m_num_switches` is gone.
- `kernel/tests/activity_counter_test.cpp` (suite `ActivityCounter`, in the `sched` scope) and a
  system-call check in `counters_checks`.

The page by module, `feat(tools): group the monitor page by module and show CPU busy share`:

- CPU busy share sampled from the halt clocks, a dial a CPU, four totals and a filled area
  under each line (DESIGN.md, CPU busy share and The page).
- `monitor/catalogue.py`: modules and eight metrics; the page draws a section a module.

## Verification
- All tool tests: 572 ran, 2 skipped (T-0009). New: `test_monitor.py` (14) and three tests in
  `test_emu.py`.
- On `kernel.dev.obi`, 4 CPUs: 8 runs of `syscall_contract` showed as exactly 8
  `dispatcher.process.create` and `.destroy` when the drawn rates are summed over time.
- `emu add-disk list` answered while the monitor was attached. A copy of `test_qemu_device.py`
  with its paths corrected passed 2 of 2 against the moved client.
- After `emu stop` the page says the machine cannot be read and keeps the points.
- Page looked at in the built-in browser, dark and light; no console errors.
- Counters: the 4 `ActivityCounter` tests and `counters_checks` failed before the counters were
  added and pass after. `./ours test`: dbg boot, 242 host tests, 276 kernel tests (18 skipped).
  `./ours check` passes.
- On a machine: 8 runs of `syscall_contract` left the live process, thread, VMO and VMA counts
  where they were; 10 live processes is what the guest's `stats` gives (47 less 37).
- CPU busy share against the kernel's `idle.stats` on an idle dbg image: 0.1% against 0.0%
  a CPU, and the kernel's figure is 0.1% with the monitor attached or not. `lockup verb=spin
  cpu=2 ms=8000` read 100% on CPU 2 for 8 seconds (the last 98) and about 0 elsewhere; three
  spins of 300 ms read 31 each. One look costs 1.8 ms on the host.
- Not measured: what the four counters cost on their paths, more than 8 CPUs, the busy share
  under a load that is neither idle nor a spin (the folded line), the `dbg` image, what sampling costs the guest.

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
