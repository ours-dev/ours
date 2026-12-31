# monitor-programs: a tab that lists the guest's programs, runs them and samples them

**Date**: 2026-12-31

## Delivered
- `16c216a8d` takes `feat/userland-workloads` with its six tools into `feat/monitor-page`. The rest is one commit on that branch, the one that adds this file. Not merged into the baseline.
- **The page**: the tab 程序, ten programs in two groups. The overview lost the panel that ran three made-up loads, and with it the chart of a run and its before-and-during numbers.
- **The console**: `Console.run()` types a line and waits for the shell's prompt; the runner and the profiler both use it, where each had a way of its own to tell the end.
- **The profiler**: captures name their program, its line and what it printed, and the history has the hottest functions. A capture that lost samples is taken once more with them further apart.
- **Function names** lose the parameters of the function around them, the type a template returns and ABI tags, on the tab 火焰图 too.

## Verification
- **The merge**: `./ours test --all` passed on the merged tree: 252 host tests, 315 kernel tests with 18 skipped, both boots, the debugger.
- **Each program, on the built image with 4 CPUs**, by its default arguments; sampled, none lost a sample:

| Program | Run | Samples, of them busy | Hottest function |
|---|---|---|---|
| dd | 0.36 s | 1105, 300 | `Thread::Current::preempt` 13% |
| cp | 0.68 s | 1444, 383 | `Thread::Current::preempt` 18% |
| grep | 0.45 s | 1429, 382 | `grep::Pattern::advance` 15% |
| sort | 0.85 s | 1656, 562 | `Thread::Current::preempt` 11% |
| lz4 | 1.37 s | 1388, 972 | `LZ4HC_compress_generic_noDictCtx` 82% |
| sha256sum | 1.51 s | 1540, 1059 | `sha256_compress` 75% |
| syscall_contract | 0.02 s | 100, 4 | too few to say |
| counters_checks | 0.05 s | 198, 44 | too few to say |
| profile --worker | 0.16 s | 674, 164 | `spin_inner` 90% |
| pci-rescan | 0.02 s | 102, 23 | too few to say |

- **Before the periods were set**, at 1 ms for all, lz4 lost 55% of its samples, sha256sum 59%, sort 23% and cp 12%.
- **On a machine just started**, with no `/vfs/tmp/data`, sort run first had it made and passed.
- **A program that outlasts the page's patience**: sha256sum with `-n 1900` ran 78 s. At 60 s its row said that it was still running in the guest, the lines after it were refused with the reason, and the first one after its end passed.
- **The page in a browser**: 1360 wide in light and dark, 375 wide in light, no horizontal overflow, no console errors of the page; a line that fails, run and sampled, shows what the program said; the link opens that capture on the tab 火焰图.
- **Tests**: 782 tool tests with 2 skipped, `./ours check`, `npm test` 34/34. Nothing under `kernel/`, `system/` or `examples/` changed after the merge, so the boots were not repeated.
- **Not checked**: a screen reader, Linux.

## Deviations from the design
None

## Found along the way
None

## Not done
- **Stopping a program**: the shell cannot end the one in front, so neither can the page.
- **How a sampled program ended**: `profile` does not say its exit status, so the page shows what it printed and no verdict.
