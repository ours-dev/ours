# Reading lockup reports and symbolising addresses

For interactive or scripted breakpoints (`./ours run debug`, `lldb` MCP server,
`$current`/`$sched`/`$cpu`), see [debugging.md](debugging.md).

## Anatomy of a lockup report

The lockup detector (`//kernel/lib/lockup_detector`) prints one report per
boot and panics. It triggers either from QEMU's NMI (`console silent for 15s`,
or `lockup nmi`) or when a CPU misses heartbeats (`cpuN took no tick for 10 s`).

```text
lockup: dump asked for by an NMI on cpu0; each CPU's state follows
lockup: cpu0 (reporting) thread lockup-spin at +0x86132, interrupts off, 0 spin locks held, 183 ticks taken
  rip=0xffffff8840086132 (+0x86132)  cs=0x10  rsp=0xffffff88040a8d50
  (rax to r15, four lines)
lockup: cpu0 backtrace +0x86132 +0x2753c
lockup: cpu1 thread lockup-spin at +0x86132, interrupts off, 0 spin locks held, 158 ticks taken
OURS KERNEL PANIC
```

How to read it:
- **Header:** `dump asked for by an NMI` vs `cpu<N> took no tick for <T> s,
  found by cpu<M>`. In the second form, the next line shows consecutive missed
  checks per CPU (largest stalled earliest) and the stuck CPU's block appears
  last.
- **Spinning or deadlocked CPU:** look for `interrupts off`, non-zero
  `spin locks held`, and `ticks taken` lagging behind other CPUs (~100/s).
- **Unresponsive CPU:** `cpu<N> did not answer its NMI` or `was sent no NMI`
  replaces a block the detector could not capture.

## Symbolising `+0x...` offsets

The kernel image is linked at `0` (runtime slide `0xffffff8840000000`), so
every `+0x...` offset in a lockup or panic backtrace is the direct address in
the unstripped ELF:
- `dbg`: `out/<dir>/kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests`
- `rel`: `out/<dir>/kernel_x86.dbg.0/obj/kernel/products/bin/vmours`

`prebuilt/` ships no `llvm-symbolizer`; disassemble around the offset with
`llvm-objdump` (or inspect the full table with `llvm-nm -n -C`):

```bash
prebuilt/clang/llvm-23/bin/llvm-objdump -d -C --no-show-raw-insn \
  --start-address=0x86132 --stop-address=0x86133 \
  out/bringup.x86/kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests
```

- Backtrace entries after the first are **return addresses**: widen
  `--start-address` backwards by a few bytes to see the `call` instruction.
- Backtraces walk frame pointers inside the running thread's kernel stack, so
  a leaf function's caller may be skipped and stack switches end the walk.
