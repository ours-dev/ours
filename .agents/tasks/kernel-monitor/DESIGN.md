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
- Charts grouped by module, with metrics worked out from the counters (2026-12-26).
- Kernel counters for context switches, system calls, page faults and interrupts.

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

### Modules and metrics
`monitor/catalogue.py` holds both tables. A counter is a module's by the longest listed prefix of its
name, so a new counter shows up without a change there. A metric names the counters it needs and is
offered only when the kernel has them all: a ratio of two counts' changes on each CPU, with no value
for a second nothing happened in, or how many objects are alive, all created less all destroyed over
all CPUs. `schedule.steals` counts threads pulled, so steals a look is not a success rate.

### Kernel counters
| Counter | Where | Counts |
|---|---|---|
| `schedule.context_switches` | `Scheduler::reschedule_common()` | switches to another thread; replaces `Scheduler::m_num_switches` |
| `syscall.calls` | `syscall_dispatch()` | entries, before interrupts are on |
| `mem.page_faults` | `x86_handle_page_fault()` | every fault raised, resolved or not |
| `irq.interrupts` | `x86_dispatch_exception()` | vectors from `PlatformIrqMin` up; no exceptions, no NMI |

### CPU busy share
An estimate, chosen on 2026-12-26. Every 20 ms the monitor reads `since_ns` of each CPU's
`IdlePowerThread` halt clock, which is 0 outside a halt; a second's busy share is the share of its
looks that found the CPU running. No kernel change. The symbol and the 24-byte size of `HaltClock`
are checked, so a change to it stops the monitor with that message instead of misreading.
Set aside: reading `halted_ns` against the guest's present time, which the host does not know
without estimating a clock offset; a counter of halted time, which stands still for as long as a
halt lasts, about a second on an idle CPU.

### The page
A dial a CPU for the busy share, four totals over all CPUs (system calls, context switches,
interrupts, page faults), then a section a module. Flat colors, a light fill under each line.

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
