# metrics-architecture: metrics and clock page follow-up

**Date**: 2026-12-20

Status: **Paused / Deferred**

## Delivered

1. **Counter ABI v2 & fixes**
   - `system/public/ours/counters.hpp`: bumped `COUNTER_TABLE_VERSION` to `2`;
     kept `CounterDescriptor` at 64 bytes (`name[61]`, `type`, `unit`, `flags`);
     added `CounterUnit` and `CounterFlags`.
   - `kernel/lib/gktl/include/gktl/counter.hpp`: matched descriptor layout,
     added `GKTL_COUNTER_DEFINE_EX`, changed `max(isize)` / `min(isize)` to CAS
     loops, added `min(CpuNum, isize)`.
   - `kernel/lib/counter_export/src/counter_export.cpp`: added `offsetof` and
     enum value `static_assert`s for `unit` and `flags`.
   - `system/lib/counters/`: updated `MAX_NAME_BYTES` to `60`, bumped
     `MAX_COUNTERS`/`MAX_NODES` to `512`/`1024`, stored/exposed `unit()` and
     `flags()` in `Index`, added `include/counters/registry.hpp`, updated
     `test/counters_test.cpp`.
   - `system/service/counters/`: exposed read-only `.names` and `.counts` VMOs
     via `get_backing_memory()`, snapshotted file text across chunked `read()`
     calls (`offset == 0` refreshes, `offset > 0` reuses), closed VMO handles on
     error paths.

2. **Multi-producer `metrics` MVP (C++ OOP + DOP)**
   - `system/public/ours/metrics.hpp`: `FixedString<N>`, `MetricKind`,
     `MetricUnit`, `MetricLabel`, `MetricDescriptor`, `SchemaHeader`,
     `SummarySample` (`count == 0` emptiness invariant).
   - `system/lib/metrics/`: `sample_fold.hpp` (`constexpr`
     `std::ranges::fold_left` + concepts), `arena.hpp` (SoA `MetricArena` with
     typed `CounterHandle`/`GaugeHandle`/`SummaryHandle`), `BUILD.gn`,
     `test/metrics_test.cpp`.
   - `system/lib/protocols/include/prot/metrics.hpp` (exported in `BUILD.gn`):
     `ours.metrics.Registry` and `ours.metrics.Query` contracts.
   - `system/service/metricsd/`: SoA `ProducerRegistry`
     (`include/metricsd/registry.hpp`), `BUILD.gn`, `test/registry_test.cpp`.

3. **Clock page & `elfload::Binder`**
   - `system/public/ours/clock_page.hpp`: added `CLOCK_PAGE_OFFSET_FROM_ROOT`,
     `CLOCK_COUNTER_VA`, and `clock_page_offset()`; documented why
     `CLOCK_PAGE_BASE` must remain consistent between `userboot` and `launch`
     while `TimeValues` lives in the single shared vDSO VMO.
   - `kernel/lib/userabi/src/userboot.cpp` & `system/lib/launch/src/launch.cpp`:
     switched to `clock_page_offset()` / `CLOCK_COUNTER_VA`.
   - `system/lib/elfload/src/binder.cpp`: refactored to `enum class RelaType`,
     `std::ranges::any_of`, `to_string_view()`, `write_relocation()`, and
     `resolve_value()` while keeping its syscall-free boundary unchanged.

## Verification

Not executed inside sandbox: `prebuilt/ninja/ninja` triggers regeneration and
attempts to stat
`/Users/smallhuazi/Workspaces/projects/ours-dev/ours/.git/worktrees/ours.refactor.reasonix/HEAD`
outside the connected folder.

Local commands to verify when resumed:

```bash
./prebuilt/gn/gn gen out/bringup.x86
./prebuilt/ninja/ninja -C out/bringup.x86 \
  host/obj/system/lib/counters/test/counters \
  host/obj/system/service/counters/handler \
  host/obj/system/lib/metrics/metrics_test \
  host/obj/system/service/metricsd/registry_test \
  host/obj/system/lib/elfload/elfload_test
```

## Deviations from the design

Not recorded: the task has no DESIGN.md.

## Found along the way

Not recorded.

## Not done

- Retire `CLOCK_PAGE_OFFSET_FROM_ROOT` / fixed `CLOCK_PAGE_BASE` by moving
  `ours::TimeValues` out of the single shared vDSO VMO into a per-process
  read-only `vvar` data page, then mapping the clock page relative to each
  process's `vdso_base`.
- Wire `//system/lib/metrics:tests` and `//system/service/metricsd:tests` into
  `//:default`.
- Implement wire codecs for `ours.metrics.Registry` / `ours.metrics.Query` and
  connect the kernel `"kernel"` producer and first user-space producer to
  `metricsd`.
