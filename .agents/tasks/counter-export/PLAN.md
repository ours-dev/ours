# counter-export: the VMOs, the routing and the user-space service

**Date**: 2026-12-18
**Status**: Implemented

## Request
Expose the kernel's `GKTL_COUNTER` values to user space, read-only and behind a capability. Decided
with the user: no system call; the kernel hands out VMOs and the handle is the token; the hot path
stays a direct per-CPU access; the VMO gains no new state if an existing one serves. Steps 1 to 5
make the VMOs and route them to a component; steps 6 to 11 are the user-space service that serves
them as a directory with name lookup, completion and group reads, and its client.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Extend `VmObjectPhysical` to several runs | extend; new Type; paged with borrowed pages | extend | paused | open, see DESIGN |
| Where the unit-page collector lives | `kernel/object`; `gktl` | `kernel/object` | paused | open |

## Steps
Each step starts with a failing KTEST and is verified by `ktest all` on the dbg image.

1. **A physical VMO of several runs.** `VmObjectPhysical::create` takes a list of runs; size is their
   sum; `lookup_contiguous` answers inside one run and BadState across a gap; a new `run_at(offset)`
   gives the contiguous bytes from an offset; `VmMapping::map_physical` maps run by run. One run
   behaves as before. Failing test first: a two-run VMO's lookups and its mapping's frames.
2. **The creator decides whether a physical VMO maps cached.** `VmObject::Flags::Cached` goes to
   `VmObjectPhysical::create`, is kept in the VMO's flag word, and `VmaDispatcher::map()`
   leaves out `Discache` only for a VMO that has it; without it a window maps uncached as today.
   Failing test first: cached with the option and uncached without, for RAM and for a device window,
   as `VmaPhysical.MapsPhysicalWindowUncached` already checks for one run.
3. **Counter pages own their pages, and a VMO over them.** `kernel.ld` pads the counter section to a
   page; `gktl::Counter` exposes where the storage is (its handle and padded size) and nothing else
   changes; `kernel/object` collects every CPU's counter pages into one VMO, without Write. Failing
   test first: `Counter::add(cpu, n)` is read back through the VMO's frame at
   `cpu * stride + index * 8`, for every CPU.

4. **The two VMOs reach init.** `counters.hpp` (the layout), `HandleType::VmoCounters` and
   `VmoCounterNames`, `counter_export::make_names` with the descriptor/slot check,
   `write_bootstrap` minting both (its handle arrays grow to 17), userboot forwarding them (16), init
   taking them and saying so. Failing test first: `Counter.NamesVmoDescribesTheCounts`.

5. **`ours.boot.Counters` reaches a component.** `prot::counters` codec and client, `CountersServer`
   in init, the built-in in `builtins.json` and `realm.cpp`, the offer to `routing_checks` in the dev
   image. Failing tests first: `counters_test` (codec), `counters_client_test` (client over the fake
   kernel), and `check_counters()` in `routing_checks`, which reads the table, maps the counts read
   only and finds a counter every boot moves.

6. **A name index and the reading of counts, from bytes.** `//system/lib/counters`: `Index` (segment
   trie, sorted siblings, typed `Group`/`Counter`/`Entry` views, `build` carrying its refusal),
   `Reader` (fold by type), `CounterSet` (the two together, from one `Layout`), `check_table`.
   Failing tests first: `counters_test` (index, set, reader, table).
7. **The enumerators, generated.** `gen_ids.py` writes `counters/ids.hpp` from the `GKTL_COUNTER`
   lines of the kernel's sources; depfile lists everything looked at. Failing test first:
   `test_gen_ids.py` and `CounterIds.*`.
8. **The directory service.** `//system/service/counters`: `Handler` (an `ioservice::NodeHandler`
   over the index and reader, with `.group` files), the `counters` program, its manifest, the dev
   image children and offers. Failing test first: `handler_test`; on target `counters_checks`
   (listing, group, live, refusals).
9. **init's handle budget by use.** `init::DirectoryUses`, `pools.hpp`, `Realm::run`. Failing test
   first: `directory_uses_test`; negative control: a pool of 5 refuses `routing_checks`'s and the
   shell's uses with a log line.
10. **The client.** `counters/path.hpp`, `file_text.hpp` (the counter and group files, written and
    parsed in one place) and `completions.hpp`, tested on the host;
    `counters::Client` over `fsio`, user toolchains only. Failing test first: `text_test`; on target
    `counters_checks`' `check_client`.
11. **The enumerators against the kernel.** `routing_checks`' `check_counter_ids`, both ways, shown
    able to fail by corrupting one generated name.

## Files
- `system/lib/counters/`: the index, counter set, reader, file text, paths, completions, client, table check, `gen_ids.py`, tests.
- `system/service/counters/`: handler, program, manifests, `counters_checks`, tests.
- `system/service/init/`: `include/init/directory_uses.hpp`, `pools.hpp`, `realm.*`, tests.
- `system/service/init/test/routing_checks/`: `check_counter_ids`.
- `kernel/products/image/dev/BUILD.gn`: the two children and their offers.
- `.agents/skills/verify/scripts/boot_check.py`: `counters_checks: passed` is required.
- `kernel/mm/include/ours/mm/vm_object_physical.hpp`, `kernel/mm/vm_object_physical.cpp`: runs.
- `kernel/mm/vm_mapping.cpp`: `map_physical` per run.
- `kernel/object/vma_dispatcher.cpp`, `kernel/object/include/ours/object/vmo_dispatcher.hpp`,
  `kernel/object/vmo_dispatcher.cpp`: the cache rule.
- `kernel/lib/counter_export/`: `make_counts()` and `make_names()`, the two VMOs as mm objects;
  `kernel/lib/userabi/src/userboot.cpp` wraps them in handles and sets their rights.
- `kernel/kernel.ld`: pad the counter section to a page.
- `kernel/lib/gktl/include/gktl/counter.hpp`: where the storage is.
- `kernel/tests/vmo_runs_test.cpp`, `kernel/tests/BUILD.gn`: the KTESTs.

## Test plan
- `VmoRuns.LookupAcrossRuns`: two runs; lookups in each, across the gap BadState, past the end
  OutOfRange; one run unchanged.
- `VmoRuns.MapsEveryRunInOrder`: the mapping holds each page on its frame in run order, and one
  that starts at the second run's offset holds that run's frames.
- `VmoRuns.RefusesWhatIsNotWholePages`: no run, an empty run, an unaligned run and a run past the
  top of memory are refused, and one bad run among good ones leaves no VMO.
- `VmoRuns.MapsCachedOnlyWhenTheCreatorSaysSo`: a window is cached exactly when it was given `Cached`.
- `Counter.VmoShowsEveryCpuSlot`: a count added to each CPU reads back through the VMO's frame at
  `cpu * stride + offset()`; the VMO is cached, has no Write right, and its stride is whole pages.
- `Counter.VmoMapsReadOnlyCachedOnTheUnitsFrames`: mapped read-only, every page is the CPU's own
  counter page, readable by a program, not writable, cached.
- `Counter.NamesVmoDescribesTheCounts`: the header, every descriptor in the kernel's order, and the
  probe counter's index times 8 is its offset in the counts.
- `counters_test` and `counters_client_test` (host): both handles round-trip, a half reply or another
  protocol's reply is refused with every handle closed.
- `routing_checks`: `check_counters()`, shown able to fail by inverting its sum test once.
- `python3 .agents/skills/verify/scripts/boot_check.py`: both images boot, `ktest all` passes.
