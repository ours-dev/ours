# mm changes

## Defer zeroing in alloc_frames_contiguous when a buddy tail will be discarded (2026-12-07)

**Files**
- `kernel/mm/pmm.cpp` — strip `Gaf::Zero` from the underlying `alloc_frames()` request when `n < (1 << order)` and zero only the `n` kept frames via `std::memset()`
- `kernel/tests/vmo_contiguous_test.cpp` — poison recycled 2 MiB-aligned contiguous runs across 16 rounds to verify kept pages still arrive zeroed after dirty block reuse
- `.agents/tasks/pmm-contiguous-alloc/PLAN.md` — record the two-stage contiguous allocation optimization plan

**Symptom**
A contiguous allocation whose alignment exceeds its size (or whose page count rounds up to the next power of two) zero-filled the entire `2^order` buddy block before immediately freeing `[n, 2^order)`. On `pmm.bench`, `contig-1-align2m-zero` (`1` page at `2 MiB` alignment, `order = 9`) cost `732,437 ns/call` median because `511` discarded frames (`2,044 KiB`) were zeroed on every call.

**Cause**
`mm::alloc_frames_contiguous()` forwarded `flags` verbatim—including `Gaf::Zero`—to `mm::alloc_frames(flags, order, home)`. `prepare_alloc()` only knows the buddy block's `order`, not how many prefix frames the caller intends to keep, so passing `Gaf::Zero` down forced `prepare_alloc()` to zero all `2^order` pages even when up to `1,023` of `1,024` pages were about to be returned to the zone on the very next lines.

**Change**
When `n < nr_frames` (`nr_frames = 1 << order`), strip `Gaf::Zero` from the block allocation request and zero only `n * PAGE_SIZE` bytes of the returned block via `std::memset()`; when `n == nr_frames` (exact power-of-two requests at natural alignment), leave `Gaf::Zero` on `alloc_frames()` so the common full-block path runs unchanged:

Before:
```cpp
    auto const allocated = alloc_frames(flags, order, home);
    if (!allocated) {
        return ustl::err(allocated.unwrap_err());
    }
    auto *const block = *allocated;
```

After:
```cpp
    auto const order = std::max(get_order(n), align_order);
    auto const nr_frames = usize{1} << order;

    // Defer Gaf::Zero when only a prefix [0, n) of the 2^order block is kept,
    // so discarded tail pages are never zero-filled just to be returned.
    auto block_flags = flags;
    if (n < nr_frames) {
        block_flags = flags & ~Gaf::Zero;
    }
    auto const allocated = alloc_frames(block_flags, order, home);
    if (!allocated) {
        return ustl::err(allocated.unwrap_err());
    }
    auto *const block = *allocated;
    if (n < nr_frames && !!(flags & Gaf::Zero)) {
        std::memset(frame_to_virt<u8>(block), 0, n * PAGE_SIZE);
    }
```

**Reference**
- Zircon `PmmNode::AllocContiguous()` / `VmObjectPaged::CreateContiguous()` (`zircon/kernel/vm/pmm_node.cc`, `zircon/kernel/vm/vm_object_paged.cc`), which zeroes only the allocated pages kept by the contiguous VMO rather than any surplus pages left in the arena.
- Linux `alloc_pages_exact()` (`mm/page_alloc.c`), which splits and frees the unused tail above `size` (`free_pages_exact()` / `__ClearPageReserved`), paired with `__GFP_ZERO` or post-split clearing bounded to the requested size when carving exact allocations.

**Verification**
- `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$' kernel/mm/pmm.cpp kernel/tests/vmo_contiguous_test.cpp`: `0` diagnostics in user code.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`: `dbg PASS (5.9s)`, `rel PASS (4.8s)`, `host-tests PASS (186/186)`.
- `python3 scripts/kshell_run.py --out out/mm-oop-review "log verb=level level=info" "pmm.bench csv samples=25" "ktest sel=VmoContiguous.*"`: `VmoContiguous.CreatesContiguousMemory` `1/1 PASS`, `0` frames leaked.
- `pmm.bench` Stage 1 vs baseline (`n = 25`, QEMU x86-64 TCG `CPU=Nehalem`, 4 CPUs):

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| contig-16-zero | ns/call | ns | 24671 | 24875 | 0.99x (within noise) | +0.8% |
| contig-17-zero | ns/call | ns | 47625 | 40078 | 1.19x | -15.8% |
| contig-1-align2m-zero | ns/call | ns | 732437 | 326062 | 2.25x | -55.5% |

**Deliberately not done**
The `[n, 2^order)` surplus frames are still split and freed one order-0 frame at a time in this commit so the gain from skipping wasted zeroing (`-55.5%` on `contig-1-align2m-zero`) is isolated from Stage 2's power-of-two sub-block return.

**How it was found**
Measured via `pmm.bench csv samples=25` while investigating `docs/repairs/261031/mm.md` item 1 (`contig-1-align2m-zero` spending `~406 us` zeroing `511` discarded pages and `~326 us` freeing them individually).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why could `prepare_alloc()` not avoid zeroing the discarded `[n, 2^order)` tail when `Gaf::Zero` was passed into `alloc_frames(flags, order, home)`?
2. Why does keeping `Gaf::Zero` on `alloc_frames()` when `n == (1 << order)` preserve the exact common-case performance of power-of-two contiguous allocations?
3. Why must a regression test for deferred zeroing poison and recycle blocks across multiple iterations rather than testing `all_zero()` only once at boot?
