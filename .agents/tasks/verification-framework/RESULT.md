# verification-framework: Phase 1 verification infrastructure delivered

**Date**: 2026-12-20

## Delivered

Delivered in the working tree (uncommitted):
- Shared LLVM archive extraction (`scripts/llvm_archive.py`), refactored `scripts/fetch_llvm_coverage.py`, and host runtime fetcher (`scripts/fetch_llvm_runtimes.py`).
- Host `asan-ubsan` and `fuzzer` GN variants (`build/config/variants/BUILD.gn`, `build/config/ours/variants.gni`) and runners (`scripts/san_host.py`, `scripts/fuzz_host.py`).
- Dual-mode `ours_fuzzer()` GN template (`build/testing/fuzzer.gni`), offline smoke driver (`system/lib/testing/fuzz/smoke_main.cpp`), GN metadata manifest (`//:fuzzers_manifest`), live-fuzzer guard in `scripts/host_tests.py`, and three initial fuzz targets (`wire_fuzzer`, `manifest_fuzzer`, `container_fuzzer`) with seed corpora.
- Zero-dependency PBT library (`//system/lib/testing/pbt`) with `SplitMix64`, env overrides, and delta-debugging shrinking, plus model-based suites for `ours.btreefs` and `kernel/mm` `ProtectionRanges`.
- Shared Fake-vs-Real kernel syscall contract suite (`//system/lib/testing/contract`) covering 7 core channel/port/wait/close/debug_write behaviors, wired into host GTest, `kernel/products/image/dev/BUILD.gn`, and `boot_check.py`.
- Config and topology matrix runner (`scripts/verify_matrix.py`) with `quick` and `full` profiles and `.agents/TOOLS.md` updates.

## Verification

- Python test suite (`python3 -m unittest discover -s scripts -p 'test_*.py'`): verified directly; all tests passed.
- Host targets built and run in `out/verify-vf`:
  - `wire_fuzzer`, `manifest_fuzzer`, `container_fuzzer` (smoke mode): exit 0
  - `pbt_test`: 5/5 passed
  - `btreefs_pbt`: passed (default 40 iters in 3 ms; deep 500 iters in 18 ms)
  - `protection-ranges-pbt`: passed (default 200 iters in 4 ms; deep 1000 iters in 8 ms)
  - `host_contract_test`: 1/1 passed (7 contract cases against `fake_kernel`)
- User target built in `out/verify-vf`: `user-x86/obj/system/lib/testing/contract/syscall_contract` compiled and linked cleanly.
- GN variant evaluation: `out/san-host` (`asan-ubsan`) and `out/fuzz-host` (`fuzzer`, plus `fuzz_host.py --list`) generated cleanly.
- `clang-format`, `clang-tidy`, `gn format`, and `scripts/lint_docs.py`: clean with zero new diagnostics on touched files.
- Live `scripts/fetch_llvm_runtimes.py`, `scripts/fuzz_host.py --time 10`, and `scripts/san_host.py`:
  - `fetch_llvm_runtimes.py`: installed `asan`, `ubsan`, and `fuzzer` compiler-rt runtimes into `prebuilt/clang/llvm-23/lib/clang/23/lib/darwin/`.
  - `fuzz_host.py --time 10`: built 3 fuzz targets in 0.7s; `container_fuzzer` (11.4s), `manifest_fuzzer` (11.5s), and `wire_fuzzer` (11.5s) all passed under libFuzzer + ASan + UBSan.
  - `san_host.py`: first run surfaced 5 pre-existing ASan/UBSan test defects; after fixing all 5, full sweep passed **198/198** in 4.9s (`build` 2.5s).
- Real-kernel boot, `ktest all`, and matrix verification (after resolving the 3 pre-existing worktree compile errors, `init::MAX_INSTANCES`, `ubsan-trap` ldflags, x86-64 boot stack 16-byte alignment, `routing_checks` low-mem RAM address, `pmm.cpp` stray trace log, and the `Scheduler::Pi::common()` `Thread::State::Runnable` bitmask bug):
  - `boot_check.py --out out/verify-vf`: **ALL PASS**
    - `build`: ok (1.1s)
    - `dbg`: **PASS** (5.6s, 48 passed, 5 skipped, 0 failed)
    - `rel`: **PASS** (5.0s, 46 passed, 8 skipped, 0 failed, `9/9 required` including `syscall_contract: passed (7 cases)` on real vDSO)
    - `host-tests`: **PASS** (198/198, 4.9s)
    - `ktest all`: **PASS** (149 passed, 0 failed, 17 skipped, 55.7s)
  - `verify_matrix.py --profile full` (all 7 cells with full `dbg` + `rel` + `host-tests` + `ktest all`): **7/7 PASS**
    - `default` (`SMP=4 MEM=512`): **PASS** (82.0s, `ktest all` 149/149)
    - `up` (`SMP=1 MEM=512`): **PASS** (68.4s, `ktest all` 115/115)
    - `low-mem` (`SMP=2 MEM=128`): **PASS** (74.4s, `ktest all` 146/146)
    - `ubsan-kernel` (`select_variant=["ubsan-trap"]`): **PASS** (82.1s, `ktest all` 149/149 with zero UBSan traps)
    - `high-mem` (`SMP=4 MEM=3072`): **PASS** (64.5s, `ktest all` 149/149)
    - `numa-4` (`mm_numa=true, NUMA=1`): **PASS** (147.8s, `ktest all` 162/162)
    - `numa-trunc` (`mm_numa=true, NUMA=33`): **PASS** (69.6s, `ktest all` 161/161)
  - `san_host.py`: re-verified **198/198 PASS** (5.3s) after adding `bootmem::PhysicalMemory::retire()` unit test.

## Deviations from the design

- Added `high-mem` (`MEM=3072`) and dedicated `out/matrix-numa.x86` (`mm_numa=true`) cells to `scripts/verify_matrix.py` after verifying in `.agents/skills/verify/SKILL.md` that `NUMA=1` requires `mm_numa=true` in `args.gn` and RAM above 4 GiB requires `MEM > 2816`.
- Adjusted `ours_btreefs_pbt.cpp` to assert `ours_btreefs::insert()` returns `AlreadyExists` on duplicate keys and added a separate `Op::Kind::Update` exercising `ours_btreefs::update()` (discovered immediately by the PBT shrinker, which reduced a 38-step failure to 2 steps).

## Found along the way

- Pre-existing worktree compilation errors resolved to enable full real-kernel boot verification:
  - `system/public/ours/counters.hpp`: replaced hand-written `ours::operator|`/`operator&` (which shadowed global `::operator|` from `ustl/util/enum_bits.hpp` inside `namespace ours::*`) with `USTL_ENABLE_ENUM_BITMASK(CounterFlags);`.
  - `system/service/counters/src/counters.cpp`: replaced `auto __ = ...;` with C++26 placeholder `auto _ = ...;`.
  - `system/lib/elfload/src/binder.cpp` & `system/lib/eftl/include/eftl/elf/table.hpp`: aligned `to_string_view` parameter with `eftl::ByteRange` and completed `TableView::Iterator` (`difference_type`, default constructor, post-increment) for `std::ranges::any_of`.
- First live run of `scripts/san_host.py` surfaced 5 pre-existing memory-safety / UB defects in host tests, all fixed and verified green (198/198):
  - `kernel/lib/acpi/test/debug_test.cpp` — UBSan misaligned `u32` store (fixed with `std::memcpy`)
  - `kernel/lib/acpi/test/table_set_test.cpp` — ASan `heap-buffer-overflow` from `xsdt->header.length += 1` past 44-byte blob (fixed to `length -= 1` inside mapped bounds)
  - `kernel/lib/ktest/test/fixture_test.cpp` — ASan `heap-use-after-free` from dangling `.c_str()` across `std::vector<std::string>` reallocations (replaced with local `std::array<std::string, count>`)
  - `system/lib/ustl/test/list_hook_test.cpp` & `slist_hook_test.cpp` — ASan `stack-use-after-scope` from `AutoUnlink` hooks outliving their stack list headers (reordered header declarations before hooks)
- Matrix and `ktest all` verification surfaced 6 additional real defects, all fixed at root cause and verified green:
  - `system/service/init/pools.hpp` — `MAX_INSTANCES` (16) was full after adding `syscall_contract`; raised to 18 (within existing static assertions).
  - `build/config/variants/BUILD.gn` — `config("ubsan-trap")` passed compiler-only `-fsanitize=*` flags in `ldflags` to `ld.lld`; removed `ldflags = cflags`.
  - `kernel/arch/x86/kernel/start.S` & `kernel/arch/x86/phys/gdt.S` — `KERNEL_STACK` and `EARLY_STACK` used `align=8` instead of `align=16`, violating x86-64 SysV ABI 16-byte stack alignment and trapping under kernel UBSan during early `std::format`; aligned both stacks to 16 bytes.
  - `system/service/init/test/routing_checks/routing_checks.cpp` — `SOME_RAM` (`0x1000'0000`, 256 MiB) sat above physical RAM under `MEM=128`; lowered to `0x0200'0000` (32 MiB).
  - `kernel/mm/pmm.cpp` — removed stray hot-path `log::trace("Free frame(...)")` from `free_frames()`.
  - `kernel/kernel/task/scheduler_pi.cpp`, `kernel/include/ours/task/thread.hpp`, `kernel/kernel/task/scheduler.cpp` — `(state & Thread::State::Runnable) == Thread::State::Runnable` was always false (`Runnable = Ready | Running`), causing PI updates on `Sleeping` owner threads to dequeue/re-enqueue inactive threads and underflow `m_num_queued_threads` (breaking `IdleThread` halt/steal and `select_target_cpu`). Added `Thread::is_state_runnable()`, fixed sibling `Thread::is_state_special()`, updated `Scheduler::Pi::common()`, and added `DEBUG_ASSERT` guards in `Scheduler::dequeue_thread()`.
  - `kernel/phys/lib/bootmem/include/bootmem/physical_memory.hpp`, `kernel/mm/early_mem.cpp`, `kernel/phys/lib/bootmem/test/physical_memory_smoke.cpp` — `numa-trunc` (`NUMA=33`) panicked with `Failed to retire the boot allocator: 5` (`NoMemory`) because `retire_bootmem()` painted every free gap with a new `MemoryType::Mmu` reservation, overflowing `RESERVATION_STORAGE` (128). Replaced with O(1) infallible `PhysicalMemory::retire()` state and added host smoke test.
  - `kernel/tests/wait_queue_test.cpp` — `ASuspendGivesWayToAnOlderWalk` resumed CPU-0 interrupt-disabling `older_walk` before spawning `suspender`, starving the test thread under 8-CPU TCG (`NUMA=33`); reordered spawn/resume so `suspender` starts first.
  - `kernel/tests/memory_pressure_test.cpp`, `kernel/tests/page_reclaim_test.cpp`, `kernel/tests/steal_test.cpp` — added missing `Cpu::num_online_cpus() < 2` skip guards to multi-CPU race checks (`TheGateIsNeverShutOnALevelNoLongerInForce`, `check_zero_race`), aligned `check_watchdog()` boot-level assertions to `boot.pressure_at(free)` (handling 128 MiB `Critical` boot state), and skipped `remote_rounds()` when `< 3` CPUs exist (`SMP=2`).

## Not done

- Phase 2: Soak runner (`scripts/soak_kernel.py`), expanded syscall/driver fault injection, targeted host mutation audits.
- Phase 3: Structured kernel tracing (`ktrace` -> Perfetto) and QEMU stateful syscall grammar fuzzer.
