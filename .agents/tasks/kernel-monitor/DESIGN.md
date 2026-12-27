# kernel-monitor: trend dashboard of a running kernel's counters, drawn on the host

**Date**: 2026-12-26
**Status**: Implemented

## Problem
There is no way to watch a running kernel. It keeps 50 per-CPU counters (`gktl::Counter`), and
they can only be read once at a time, from inside the guest (`stats` in the shell).

## Goals and non-goals
Goals:

- A web page on the development host that draws how fast each counter moves, per CPU, while the
  kernel runs under QEMU.
- Only the counters that exist today.

Non-goals:

- A timeline of which thread ran where (later, with its own kernel mechanism).
- Run queue, thread or lock state.
- Real hardware.

## Design
### Reading (verified 2026-12-26)
The host reads guest memory with QMP `memsave`; the guest runs no code for it. CPU `c`'s count of
counter `i` is at

    SLIDE + &__gktl_counter_start + CpuLocal::CPU_OFFSETS[c] + 8 * i        (modulo 2^64)

with `SLIDE = 0xffffff8840000000` (`tools/ours/emu/gdb_session.py`) and the two addresses from the
symbols of the ELF that `<image>.debug.json` names. Names, types and the monotonic flag are the
descriptors between `__gktl_counter_desc_start` and `_end`.

Checked on `kernel.dev.obi`, 4 CPUs: 50 descriptors decoded; 49 monotonic sums printed by the
guest's `stats` each lay between a host reading taken before and one taken after (11 of them
moving); one reading of all CPUs took 1.4 ms.

### Serving and drawing
`./ours monitor [NAME]` attaches to an emulator of `./ours emu list` by its record, which now holds
the QMP socket `emu start` gives every machine (`host_gate.directory()/qmp/`). One thread takes a
sample a second and keeps the last 120 points; an HTTP server on 127.0.0.1 hands them to
`tools/ours/monitor/page.html`, which draws a chart a counter.

- The QMP connection is held for one sample only: QEMU greets one client at a time, and
  `emu add-disk` needs the socket too.
- A failed reading drops what was found about the machine and the previous sample, so no rate spans
  the gap; the points already taken stay.
- A count is drawn as a rate only when its descriptor says it is a monotonic Sum.
- Past 8 CPUs a chart has one folded line, the tooltip each CPU's value.

## Alternatives considered
- A guest program that prints the counters on the serial line: puts load and output into the system
  being watched, and stops when the guest stops.
- Reading through the gdbstub with `lldb_ours.py`: halts the guest for every reading.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| How it is started | attach to a running `./ours emu start` / boot its own machine | attach: `./ours monitor [name]`; `emu start` then always opens a QMP socket | | the recommendation, 2026-12-26 |
| What a chart shows | rate per second, one line a CPU / running total | rate, grouped by the name's first segment, unchanged counters folded away; a non-monotonic counter shows its value | | the recommendation, 2026-12-26 |
| What the page is made of | Python standard library and one HTML file / a charting library | no third-party dependency | | the recommendation, 2026-12-26 |

## Testing and verification
Host unit tests for address arithmetic, descriptor decoding and rate folding over fixed bytes. End to
end by hand: run a program a known number of times and sum the drawn rates of what it creates.

## Open questions
- With KASLR on, the slide is not the constant above; the monitor would have to be told it.
- Whether `memsave` delays the guest measurably at the chosen refresh rate is not measured.
