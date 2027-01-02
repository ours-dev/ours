# Debugging a failed boot

Use the `lldb` MCP server (`.mcp.json`, served by
`tools/ours/emu/lldb_mcp.py`): its `command` tool runs one lldb command in a
live debugger and returns the output. The debugger already has
`tools/ours/emu/lldb_ours.py` loaded, so `cl`, `cpus`, `cpu`, `nodes`,
`kthread` and the names below work from the first command. `./ours test` runs
each of them against the booted dbg image (`tools/ours/test/debugger.py`), so a
renamed kernel field fails there; a `?` in their output means a field they could
not read. `./ours run debug`
and `tools/ours/emu/lldb_ours.py` document themselves; read their docstrings
for detail.

## One command

For one look at one place, no server and no second terminal:

```bash
./ours run debug --break vpanic --run cpus --run kthread
./ours run debug --run nodes
./ours run debug --type 'ktest sel=Steal.*' --break vpanic
./ours run debug --type 'crash how=panic' --break vpanic --run kthread
./ours run debug bringup x86 dbg.0 --break start_kernel --run 'p $rip'
```

It boots, attaches with the kernel commands loaded, stops at the first
`--break` hit (a function or `file:line`; with none, at the end of the boot),
prints a backtrace and what each `--run` printed, and shuts the machine down.
Exit 0 means the stop was reached and every command succeeded; a place never
hit prints where each CPU is instead. `{cpu}` in a command runs it for every
CPU (`--run 'kthread {cpu}'`). For anything that takes stepping, use the live
debugger below.

`--type LINE` types one line into the kernel shell (dbg only) once the boot is
over, with the `--break` places set just before, so a test or command that
panics stops with its backtrace. What the guest said to the line is printed,
debug lines left out. With no `--break` it stops when the line has finished; a
panic then ends the machine, and the report it printed is all there is. A long
`ktest` may need a larger `--timeout`.

`./ours test` prints the line to run under a kernel test that failed and a
boot that panicked, as `look:`, with the build directory and machine filled in.

## The current CPU's thread and scheduler

In any expression, `$current` is the `Thread *`, `$sched` the `Scheduler *` and
`$cpu` the number of the selected thread's CPU, in the kernel or in ring 3,
worked out each time they are used:

```bash
./ours run debug --break vpanic --run 'p $current->m_tid' --run 'p $sched->m_fair.m_load'
```

`cpu 2` selects CPU 2's thread, so that the names, `bt` and the registers are
its; `cpu` alone says what the selected one runs. Fields only: a stopped kernel
cannot run an accessor such as `is_active()`. Before the CPU has its per-CPU
unit, `$cpu` is -1 and a field read through the other two is an error.

## Attach and stop where you want

1. Start `./ours run debug` in the background. It boots the image halted
   before its first instruction, links the matching ELF to
   `out/.debug/kernel.elf`, and prints `gdbstub ready on localhost:<port>` when
   it can be attached. It never exits on its own.
   - A private build: `OUT=out/<dir>` (relative to the repo root is fine;
     `./ours run debug` resolves it before publishing the symlink).
   - Another session may be debugging too: pick your own `PORT`.
2. Through the `command` tool, one command per call:
   `target create out/.debug/kernel.elf`, then
   `target modules load --file kernel.elf --slide 0xffffff8840000000`, then
   `gdb-remote localhost:<port>`. The session is now stopped at the reset
   vector (`0xfff0`).
3. Set breakpoints now (`breakpoint set -n start_kernel`, `-n vpanic`). QEMU
   implements them itself, so they hold even though the kernel is not loaded
   yet.

## Run, wait, inspect

- `continue` returns at once ("Process 1 resuming"). Poll `process status`
  every second or two until it says `stopped` and shows the stop reason.
- `process interrupt` stops a running kernel, landing on whichever vCPU it
  catches; `thread list` shows all of them.
- Inspect only while stopped: `bt`, `register read`, `memory read`, `cl <var>`.
  While running these fail with "requires a process which is currently
  stopped".
- The server handles one request at a time, so a command that blocks holds up
  every call after it.
- Finish with `process kill`, then stop `./ours run debug`. The link it wrote
  belongs to whoever booted last; leave it.

## Without the MCP server

`/usr/bin/lldb --batch` with the attach line `./ours run debug` prints, plus
`-o 'breakpoint set -n vpanic' -o 'continue' -o 'bt all'`. Boot under the
gdbstub is far slower than the ~3 seconds of a normal boot; allow over a minute.

To place a bare instruction address from a crash dump without a debugger, look
it up in `out/<dir>/kernel_x86.dbg.1/obj/kernel/products/bin/vmours` with
`prebuilt/clang/llvm-23/bin/llvm-nm -C -n` or `llvm-objdump -d`; the kernel runs
at slide `0xffffff8840000000`.
