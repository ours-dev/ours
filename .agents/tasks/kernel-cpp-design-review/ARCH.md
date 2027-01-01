# kernel-cpp-design-review: ARCH: kernel/arch, kernel/platform, kernel/lib/{arch,code_patching,unwind,ccrt}

Paths are relative to the repository root. `verified` = I opened the cited lines and checked callers with grep.
`judgement` = the lines are as cited, but the harm is an inference I did not reproduce. Nothing was built, run or edited.

## Coverage

**Read fully**
- `kernel/arch/x86/kernel/**` (.cpp and headers), `apic/`, `mm/`, `lib/page_tables`, `lib/idle_states`, `phys/` with `bootshim/shim.cpp`, `lib/arch/include/arch/**` except the files named below.
- `kernel/arch/{arm,riscv}` headers and the riscv `start.S`.
- `kernel/platform/**`.
- `kernel/lib/arch` paging headers, io, sysreg, auto_interrupt, tick, machine, random.
- `kernel/lib/code_patching`, `kernel/lib/unwind`, `kernel/lib/ccrt` sources and public headers.

**Skimmed**: `arch/asm.hpp` (first 80 of 360 lines), `nospec.hpp`, tests (through grep for callers only).

**Not opened**: x86 `.S` files, test bodies, `code_patching`'s gni/py, and the small neutral headers `interrupt/options/syscall/tlb/cache/types.hpp` in `kernel/lib/arch`.

Line numbers are as of `fd6c86c93`. Between my reading and that commit only `mm/arch_vm_aspace.cpp` changed in this area (shootdown counters); `faults.cpp` and `mm/fault.cpp` did not.

## Shape of the subsystem

- `mm::ArchVmAspace` owns one `PageTable`, one `IoBitmap` and the mask of CPUs that have it loaded. It decides which CPUs a TLB shootdown asks. `TlbShootdownBatch` gathers ranges for up to 4 address spaces.
- `mm::PageTable` owns the root and `m_lock`. The walks are in its CRTP base, `page_tables::X86PageTableImpl`. User tables also have one lock word per last-level table.
- `arch::XApic` / `arch::IoApic` wrap registers. `ApicTimerEvent` (per CPU) is the clock event device, and its mode and rates are class-wide statics.
- `HpetChannel` / `HpetClockSource` share the HPET through file globals. `LEGACY_TIMER` says which device IRQ0 belongs to.
- `platform/pc` turns the MADT and HPET tables into calls on the above. `platform/mmio.cpp` remembers which physical addresses are the kernel's.
- `kernel/lib/unwind` is an allocation-free CFI reader and stepper; its users are the sampler and the lockup detector. `kernel/lib/ccrt` is the Itanium ABI runtime.
- `kernel/lib/arch/paging` is a second page-table engine, kept for phys by the user's decision.

There is little OOP/DOP conflict here. The register wrappers are small value types, the hot walks are already CRTP with inlined actions, and the driver tables are constexpr. The recurring weakness is mode or validity held as loose globals beside the object it describes (ARCH-2, 5, 6, 9, 17).

## Findings

### ARCH-1 [Bug] [High] `InvariantTsc` is never set, so the TSC clock source is never enrolled
- **Where**: `kernel/arch/x86/lib/arch/include/arch/x86/processor/feature.hpp:45`, `:59-66`; effect at `kernel/arch/x86/kernel/time/tsc.cpp:61-64`.
- **Sequence**: line 45 reads CPUID leaf 0, whose EAX is the highest *basic* leaf (a small number such as 0x20). Line 59 compares that with `0x80000007`. The test is false on every CPU, bit 8 is never read, and `tsc_time_init()` logs "not invariant" and returns.
- **Record**: already in `.agents/tasks/review-last-three-days/REVIEW.md:149` (M9); the code still has it, and no open ticket covers it (`./ours ticket list` at `fd6c86c93`). The record says two later bugs are hidden by this one (`Flags::HpClock` never set; the anchor page bound to the HPET counter) and that the three must be fixed together. Fixing this one alone would make user-space clock reads wrong.
- **Why the type let it happen**: the check for the extended range exists, but only inside `dispatch_cpuid()` (`cpuid_observer.hpp:38-43`). See ARCH-10.
- `verified`

### ARCH-2 [Bug] [Medium] A failed HPET initialisation leaves IRQ0 taken from the PIT
- **Where**: `kernel/arch/x86/kernel/time/hpet.cpp:339-365`, `:404-409`.
- **Sequence**:
  1. `setup_pit()` has made the PIT the owner of IRQ0 (`time.cpp:76-81`).
  2. `hpet_init_internal()` enables the legacy route (`:350`), which disconnects the PIT from IRQ0, and unmasks the line (`:356`).
  3. The counter does not advance, so it returns `BadState` (`:362-365`). Nothing turns the legacy route off.
  4. `hpet_init()` returns before it enrols any comparator. The tick device is still the PIT, whose interrupt no longer arrives.
  5. Jiffies stop. `wait_for_jiffies()` gives up (`local_apic.cpp:495-503`, `:582-584`), so the local APIC timer is not calibrated or enrolled either.
- **Second case, same lines**: `enable_cnf()` is called only inside `if (support_legacy())`. An HPET without the legacy route whose counter firmware left stopped is never started, and is rejected at `:362` as broken.
- **State left behind**: `HPET_CHANNELS` (`:302`), `HPET_FREQUENCY` (`:323`), `HPET_MMIO` (`:383`) and the channel array stay set; only `HPET_MMIO_PHYS` is reset (`:407`).
- Not in `docs/repairs`; `261004/x86-clock` #1 and #2 are different cases. The code path is `verified`; that such hardware is met in practice is `judgement`.

### ARCH-3 [Bug] [Low] "No ACPI" is documented as legitimate, but both users dereference a null pointer
- **Where**: `kernel/platform/pc/acpi.cpp:56-64` (the comment and the early return), `:45` (a failing `from_rsdp` is dropped without a log); `kernel/platform/pc/interrupt.cpp:90-93`; `kernel/platform/pc/hpet.cpp:12-14`.
- **Sequence**: a loader hands over no RSDP, or a table fails validation. `ACPI_TABLES` stays null. Both users have only `DEBUG_ASSERT(tables)`, which is compiled out at `KERNEL_DEBUG_LEVEL` 0 (`system/public/ours/assert.hpp:171-177`; 0 is the default in `build/config/BUILDCONFIG.gn:67`). `tables->find()` then runs on null during boot. `madt` has the same shape at `:92-93`.
- **What is wrong**: the comment says one thing and the users require another. When validation fails, nothing says why.
- `verified`

### ARCH-4 [Bug] [Low] The TSC deadline may be written before the mode change it depends on
- **Where**: `kernel/arch/x86/apic/local_apic.cpp:350-366` (LVT writes, memory-mapped), `:309-318` and `xapic.hpp:75-77` (the `WRMSR`).
- **Sequence**: `set_mode_oneshot()` writes the LVT timer register to select deadline mode with an uncached store. `set_next_event_tick_deadline()` then executes `WRMSR IA32_TSC_DEADLINE`, which is not a serialising write. If the MSR write takes effect first, the timer is still in counting mode and ignores it. That CPU then has no pending timer until something arms it again.
- The Intel SDM (local APIC chapter, TSC-deadline mode) requires software to order the two in xAPIC mode, with MFENCE. No fence is on this path (grep for `mfence` finds only `arch/x86/cache.hpp`).
- `judgement`: the missing fence is verified; no lost deadline was observed.

### ARCH-5 [D] [High] The local APIC timer's mode is held in two places that must agree
- **Requirement**: one machine-wide choice, made once on the boot CPU: count bus cycles, or compare against the TSC. It fixes how the timer is armed, stopped and set up, and at which rate the device is enrolled.
- **Current state**
  - `USE_TSC_DEADLINE` (`kernel/arch/x86/apic/local_apic.cpp:244`) is branched on in `stop_oneshot()` (`:177`), `setup_timer()` (`:349`) and `init_apic_timer()` (`:740`).
  - The same fact is also stored as two patched entries in the mutable `VTABLE` (`:253`, `:342-343`). The comment at `:248` calls it unlike every other driver's table.
  - Five public mutable statics (`APIC_HZ`, `APIC_PERIOD`, `DIVISOR_LOG2`, `TSC_HZ`, `USE_TSC_DEADLINE`, `:223-244`) are written by a free function, `apic_calibrate_clock()` (`:570`, `:692-694`).
- **Evidence of harm**: a reader must pair the mode with the right rate by hand. The comment at `:306-308` records that this already went wrong: every deadline was off by the ratio of the two clocks. A flag saying "deadline" with a counting table, or a deadline mode with `TSC_HZ == 0`, can be written down. One of the two patched slots changes nothing: `shutdown_deadline()` (`:320-324`) has the same body as `shutdown()` (`:190-194`).
- **Constraints**: the object is `CPU_LOCAL` and replicated byte for byte (`:143-147`), so nothing in it may point into itself. The mode is known only after calibration, before any AP runs or any device is enrolled (`:697-700`). Constexpr ops tables for driver families are settled.
- `verified`

### ARCH-6 [D] [Medium] The HPET's state is five file globals shared by two classes
- **Requirement**: either there is a usable HPET (mapped registers, a frequency, its channels, a decision about the legacy route), or there is none.
- **Current state**: `HPET_MMIO`, `HPET_MMIO_PHYS`, `HPET_FREQUENCY`, `HPET_CHANNELS`, `HPET_LEGACY_IRQ_ENABLED` (`kernel/arch/x86/kernel/time/hpet.cpp:53-59`) are filled at four points (`:302`, `:323`, `:353`, `:383-384`). Who drives IRQ0 is a separate fact, in `LEGACY_TIMER` (`time.cpp:32-50`), which must match both the legacy route and the device the tick layer bound. The comment at `time.cpp:20-24` says the match is kept by the order of two ratings.
- **Evidence of harm**: the mixture after a failed init (ARCH-2). Records of the same boundary failing in other ways: `docs/repairs/261004/x86-clock.md` #1 and #2, and `docs/repairs/260903/x86-clock.md` #7 (the flag is written, never read). Counting ARCH-2, four separate problems have now been found at this one hand-over.
- **Constraints**: the counter must run before channel 0 is programmed (`hpet.cpp:333-334`). The line is masked through the irq layer, which exists only from `InitLevel::Irq`. The handler may run at any moment and reads the device atomically (`time.cpp:26-31`).
- `verified`

### ARCH-7 [D] [Medium] The per-table page-table lock is hand-written, and lockdep cannot see it
- **Requirement**: exclusive access to one last-level table, held with interrupts off, one word of storage in `page::MmuBody`, inside `m_lock` when both are held.
- **Current state**: `PageTable::lock_last_level()` / `unlock_last_level()` (`kernel/arch/x86/mm/page_table.cpp:63-87`) spin on `std::atomic_ref<u32>`. Interrupts are turned off by the caller, separately, in seven places (`:92`, `:104`, `:128`, `:142`, `:170`, `:188`, `:229`). The design is on record (`docs/changes/261130/mm.md:138-152`, `docs/perf/261130/page-fault-ptlock.md:63`). I found no statement there about lockdep.
- **Evidence of harm**: the order `m_lock` then `ptl`, and the rule "interrupts off", are kept only by prose. A new fast path that forgets the disabler compiles. An interrupt handler on that CPU that touches the same table would then spin forever, and no checker would name the lock. `kernel/arch/x86/kernel/include/ours/arch/x86/page_table.hpp:25-29` and `page_tables.hpp:226-229` still describe a single lock taken around every walk.
- **Constraints**: 4 bytes at most in `MmuBody` (24 of 32 bytes used), zero-initialised, taken on every user page fault.
- The structure is `verified`; the deadlock is `judgement` (I found no such path today).

### ARCH-8 [D] [Medium] The architecture address-space interface reports through nullable out-parameters and `void *`
- **Requirement**: map, unmap, query and harvest must report how much they did, including after a partial failure.
- **Current state** (`kernel/arch/x86/mm/include/ours/mm/arch_vm_aspace.hpp`)
  - `query(VirtAddr, PhysAddr *, MmuFlags *, usize *size = nullptr) -> Status` (`:75`). Inside, the answer is an `Option<Mapping>` that is taken apart into three pointers (`page_table.cpp:226-252`).
  - `map` / `map_bulk` / `unmap` with a nullable `usize *` count (`:46-60`); `map_bulk` takes `PhysAddr *` plus a count, non-const although the walk below takes `PhysAddr const *` (`page_tables.hpp:757`).
  - `harvest_accessed(..., AccessedVisitor visit, void *context, usize *cleared, ...)` (`:89-91`). The function pointer is declared in `kernel/mm/include/ours/mm/types.hpp:34` and passed through signatures in four more `kernel/mm` headers.
- **Callers** outside tests, in `kernel/mm/vm_mapping.cpp` unless named: `query` 4 (`:750`, `:879`, `:944`, `kernel/mm/vmm.cpp:27`), `map` 3 (`:855`, `:1013`, `bootstrap.cpp:151`), `map_bulk` 3 (`:93`, `:316`, `:863`), `unmap` 4 (`:207`, `:516`, `:569`, `:656`), `protect` 2, `harvest_accessed` 1 (`:614`), `remap` 1 (`:1023`). Tests call `query` about 35 times.
- **Evidence of harm**: all four production `unmap` calls pass `nullptr` for `unmapped`, so that report has no reader outside tests. Each `query` caller declares `PhysAddr pa; MmuFlags flags;` before the call, and the values mean nothing on failure. `*cleared` is dereferenced unconditionally (`arch_vm_aspace.cpp:320`), while `mapped`, `unmapped` and `size` may be null: one interface, two rules. `unmap_pages()` takes `UnmapOptions` and discards it (`page_table.cpp:137-138`).
- **Constraints**: the count after a partial failure is part of the contract (`arch_vm_aspace.hpp:41-45`). The visitor crosses `VmObject`'s virtual or per-type calls in `kernel/mm`, so its form is shared with the MM area.
- `verified`

### ARCH-9 [D] [Low] An `IoApic` exists in a state where its answers are wrong
- **Requirement**: an `IoApic` can answer which GSIs it owns.
- **Current state**: `init()` sets the physical base and first GSI (`kernel/arch/x86/lib/arch/include/arch/x86/apic/ioapic.hpp:92-96`; its `VirtAddr` parameter is unnamed and unused). `reset_mmio()` later sets the register pointer and reads the pin count (`:98-104`). The objects are built in one container and copied into a second, leaked one (`kernel/platform/pc/interrupt.cpp:99-105`, `io_apic.cpp:225-231`).
- **Evidence of harm**: between the two calls `irq_count()` answers 1 and any register access goes through a null base. The comment at `io_apic.cpp:267-270` warns that a check placed earlier "would test nothing". `DEBUG_ASSERT(result)` at `:251` is followed by an unchecked `*result` at `:253`, so a failed mapping is dereferenced in a release build.
- **Constraints**: mapping needs the kernel address space, and two IO-APICs may share a page (`:233-238`).
- `verified`

### ARCH-10 [L] [High] CPUID is issued by seven hand-written wrappers, each with its own rules
- **Where**: `feature.hpp:92-106`, `cpuid_observer.hpp:24-29`, `machine.hpp:16` and `:32`, `random.hpp:16`, `pmu.hpp:30` and `:35`, all under `kernel/arch/x86/lib/arch/include/arch/x86/`.
- **Evidence**: only one of them knows that an extended leaf needs the extended maximum. ARCH-1 is the result. `X86CpuFeature::init()` declares 16 `u32` variables for four reads (`feature.hpp:41-72`) and uses 6 of them. `AddrSizeCpuIdObserver` discards three of its four arguments (`cpuid_observer.hpp:69-72`) and writes through stored references.
- **Replacement**: one reader that returns the registers, and one that answers only for a leaf the CPU has.
  ```cpp
  struct CpuidRegs { u32 eax, ebx, ecx, edx; };
  auto cpuid(u32 leaf, u32 subleaf = 0) -> CpuidRegs;

  /// None when the CPU does not implement |leaf|, in either range.
  auto cpuid_if_supported(u32 leaf, u32 subleaf = 0) -> ustl::Option<CpuidRegs> {
      if (cpuid(leaf & 0x8000'0000U).eax < leaf) { return ustl::NONE; }
      return ustl::some(cpuid(leaf, subleaf));
  }

  // before: if (max_leaf >= 0x80000007U) { u32 eax = 0; ... cpuid(0x80000007U, 0, eax, ebx, ecx, edx); ... }
  // after:
  if (auto const power = cpuid_if_supported(0x8000'0007U)) {
      set(CpuFeatureType::InvariantTsc, bit_is_set(power->edx, 8));
  }
  ```
- **Sites**: the 7 `asm` blocks, plus 5 `dispatch_cpuid()` calls (`mmu.cpp:65`, `idle_power_thread.cpp:153,155,158,162`) that can keep their form and use it inside. The 0x8000'0007 line changes behaviour and must land with the rest of ARCH-1's chain.
- `verified`

### ARCH-11 [L] [Medium] `kernel/lib/unwind` is a C interface written in C++
- **Where**: `kernel/lib/unwind/include/unwind/cfi.hpp:47-57`, `:98-108`; `fde_index.hpp:31-48`; `unwinder.hpp:35-39`, `:48-53`, `:62`.
- **Evidence**
  - `identify_entry`, `parse_cie`, `parse_fde`, `locate` and `MemoryReader::read` return `bool` with the value in a pointer.
  - `FdeIndex::build(section, id, void *context, Sink, size_t *count)`: in `kernel/lib/sampler/src/session.cpp:124-129` the counting caller passes `&count` as both `context` and `count`, and casts it back from `void *`. The filling caller does the same with a vector (`:144-153`).
  - `Section`, `FdeIndex::init` and `Unwinder` each take pointer and length.
  - The sink and the reader are used only during the call, so neither needs type erasure.
- **Replacement**
  ```cpp
  struct RecordHeader { EntryKind kind; std::uint64_t length; };
  auto identify_entry(Section const &, std::uint64_t offset) -> std::optional<RecordHeader>;
  auto parse_cie(Section const &, std::uint64_t offset) -> std::optional<Cie>;
  auto parse_fde(Section const &, std::uint64_t offset, Cie const &) -> std::optional<Fde>;

  /// How many entries went to |sink|; none when the framing is broken or |sink| refused one.
  template <std::predicate<Entry const &> Sink>
  static auto build(Section const &, std::uint32_t id, Sink &&sink) -> std::optional<std::size_t>;

  // session.cpp, the counting pass:
  auto const count = unwind::FdeIndex::build(section, 0, [](Entry const &) { return true; });
  ```
  `Unwinder` takes `std::span<Section const>` and `FdeIndex const &`. `step()` takes the reader as a constrained template, or keeps `MemoryReader` if a template would grow the interrupt path. The library uses only `std` types today; use `ustl::Option` instead if it may depend on ustl.
- **Sites**: production `session.cpp:129`, `:153`; `sampler/src/kernel_unwinder.cpp:22-49`; `sampler/src/frame_pointers.cpp:6`; `lockup_detector/src/report.cpp:210`; the host tests are the larger part.
- `verified`

### ARCH-12 [L] [Medium] The rule "where is this FDE's CIE" is written three times, and a record length can wrap
- **Where**: `kernel/lib/unwind/src/unwinder.cpp:346-354`, `src/fde_index.cpp:48-55`, `src/cfi.cpp:177-188`; length at `cfi.cpp:45`.
- **Evidence**: the three copies must agree, or `parse_fde()` rejects the FDE (`cfi.cpp:189`). Separately, `*length = 4 + record_length` is 32-bit arithmetic. A length field of `0xFFFFFFFC` gives 0. The bounds check at `fde_index.cpp:37` passes, `offset += 0` at `:72`, and the build loops forever. Input is the kernel's own `.eh_frame`, so only a corrupt image reaches it. `cfi.cpp:157` has the same sum, but fails safe.
- **Replacement**
  ```cpp
  /// The section offset of the CIE that the FDE at |fde_offset| names.
  auto cie_offset_of(Section const &section, std::uint64_t fde_offset) -> std::optional<std::uint64_t>;

  *length = std::uint64_t{4} + record_length;
  ```
  In `evaluate()`, "advance, and stop past the target" is repeated for five opcodes (`unwinder.cpp:110-172`), and "offset" and "restore" twice each. Two local lambdas remove those.
- **Sites**: 3 for the helper, 1 for the sum.
- `verified`

### ARCH-13 [L] [Medium] `PageTable` repeats its "try one table, else lock everything" protocol seven times
- **Where**: `kernel/arch/x86/mm/page_table.cpp:91-98`, `:103-119`, `:127-134`, `:141-148`, `:169-176`, `:187-194`, `:228-235`.
- **Evidence**: each copy must test `splits_large_leaves()`, turn interrupts off for the fast try only, and take `m_lock` for the rest. The interrupt rule of ARCH-7 depends on all seven being right. `remap_page()` also repeats the local-flush block inside itself (`:106-109`, `:115-118`).
- **Replacement**: one private template. Locks, order and extent stay as they are.
  ```cpp
  /// |fast| answers none when the range is not in one last-level table.
  template <typename Fast, typename Full>
  auto with_narrowest_lock(Fast &&fast, Full &&full) -> std::invoke_result_t<Full> {
      if (splits_large_leaves()) {
          ::arch::AutoInterruptDisabler irq_guard;
          if (auto const done = fast()) { return *done; }
      }
      Guard<sync::SpinLock, IrqSave> guard(m_lock);
      return full();
  }

  auto PageTable::protect_pages(VirtAddr va, usize n, MmuFlags flags) -> Status {
      return with_narrowest_lock([&] { return try_protect_single_pt(va, n, flags); },
                                 [&] { return protect(va, n, flags); });
  }
  ```
- **Same cause, one layer down**: the `try_*_single_pt()` functions copy the full walks' prologue and entry action. Lookup prologue: `page_tables.hpp:467-483`, `:494-510`, `:534-550`. Harvest action: `:554-566` against `:702-714`. Narrow action: `:511-519` against `:660-666`. One `single_table_of(va, n)` and one factory per action would remove them. The comment at `:655-659` says the capture form there was chosen from instruction counts, so check `docs/perf/261025/page-walk.md`'s numbers again after a change.
- **Sites**: 7 and 6. `verified`; that the template costs nothing is `judgement`.

### ARCH-14 [L] [Medium] Two copies of the page-run coalescer, with two ways to say "too many"
- **Where**: `HarvestRuns::record` (`kernel/arch/x86/lib/page_tables/include/page_tables/page_tables.hpp:142-167`) and the second half of `TlbShootdownBatch::record` (`kernel/arch/x86/mm/arch_vm_aspace.cpp:540-561`; fields at `arch_vm_aspace.hpp:176-187`).
- **Evidence**: same capacity (4), same saturating page sum, same "extend the previous run" test. The first says "gave up" with `bool overflow`. The second stores a false page count, `SINGLE_PAGE_FLUSH_CEILING + 1` (`:561`), that `flush()` must read the same way (`:604`). Callers must remember to test `overflow` before `runs` (`:337`, `:344`).
- **Replacement**: one value type, used by both.
  ```cpp
  template <usize MAX_RUNS>
  class PageRuns {
    public:
      auto add(VirtAddr va, usize pages) -> void;
      /// The runs, or none when more were added than fit.
      auto runs() const -> ustl::Option<std::span<PageRun const>>;
      auto total_pages() const -> usize;
  };
  ```
  In `ArchVmAspace`, "record in the batch if there is one, else invalidate" is written three times (`:303-307`, `:336-350`, `:386-390`): one private `drop(va, n, batch)`. The per-page `invlpg` loop is also written three times (`:468`, `:482`, `:609`): one function on a run. `runs_ptr` (`:328-332`) goes away if the runs are always collected.
- **Sites**: 2 copies, 3 + 3 repeats. Keep the 32-page ceiling a rule of the flush, not of the type.
- `verified`

### ARCH-15 [L] [Medium] The GSI-to-vector rule and the ISA override table are open-coded
- **Where**: `kernel/platform/pc/interrupt.cpp:78`, `:139`, `:170-179`, `:199-205`; `kernel/arch/x86/apic/io_apic.cpp:165`, `:176-218`.
- **Evidence**
  - "Vector = PlatformIrqMin + GSI, when it fits" is written twice forward and once backward. The comments at `:131` and `:173` explain that they must match.
  - `IOAPIC_ISA_OVERRIDES` stores `isa_irq` and `remapped` in each slot although the index already says the first. It is read by index at `:201-204` and by linear search at `:210-215`.
  - `apic_configure_irq()` has 8 positional parameters, among them `bool mask` and `u8 dst`. `IoApic::config_irq()` takes the same ones in a different order (`:176-183`). All 3 callers pass `true` for `mask`.
- **Replacement**
  ```cpp
  auto vector_of(HIrqNum gsi) -> ustl::Option<IrqVec>;   // none past PlatformIrqMax
  auto gsi_of(IrqVec vector) -> HIrqNum;

  struct IsaRoute { HIrqNum gsi; ApicTriggerMode trigger; ApicInterruptPolarity polarity; };
  auto isa_route(u8 isa_irq) -> IsaRoute;                // identity, edge, active high by default

  struct PinConfig { IrqVec vector; ApicTriggerMode trigger; ApicInterruptPolarity polarity;
                     ApicDeliveryMode delivery; ApicDestinationMode destination_mode;
                     u8 destination; };
  auto configure_masked(HIrqNum gsi, PinConfig const &config) -> void;
  ```
- **Sites**: 3 for the vector, 2 lookups, 3 callers of the configure pair (`interrupt.cpp:180`, `:206`, `io_apic.cpp:207`).
- `verified`

### ARCH-16 [L] [Medium] Two register words keep hand-paired masks and shifts, while the tree has `BitFields`
- **Where**: `IpiRequest` (`kernel/arch/x86/lib/arch/include/arch/x86/apic/common.hpp:90-150`), `IoApicRouteEntry` (`apic/ioapic.hpp:13-82`).
- **Evidence**: the same private `set_field(mask, shift, value)` is copied in both. Each setter pairs a mask constant with a bare shift number, for example `set_field(POLARITY_MASK, 13, ...)`. A wrong shift compiles, and an oversized value is masked silently. CR0, CR2, CR3, CR4, EFER and the HPET already use `ustl::BitFields` (`system.hpp:69-86`, `msr.hpp:81`, `hpet_regs.hpp:99`, `:160`, `:189`).
- **Replacement**: position and width declared once, in the form `hpet_regs.hpp:189` uses, with the typed setters kept where they convert an enum.
  ```cpp
  // before: set_field(POLARITY_MASK, 13, static_cast<u8>(polarity));
  using Layout = ustl::BitFields<Field<VECTOR, 8, "Vector">, Field<DELIVERY_MODE, 3, "DeliveryMode">,
                                 Field<DESTINATION_MODE, 1, "DestinationMode">, /* ... */>;
  // after:  inner.set<POLARITY>(std::to_underlying(polarity));
  ```
- **Sites**: 2 classes, 8 + 7 fields. `verified`

### ARCH-17 [L] [Low] A fixed array, a count and a "can't tell" flag, twice in one file
- **Where**: `kernel/platform/mmio.cpp:32-38` and `:46-51`; logic at `:64`, `:89-107`, `:115-126`, `:142`.
- **Evidence**: two of the three variables only make sense together, and "we do not know, so answer yes" is spelled `FULL == true` in one set and `KNOWN == false` in the other. A new reader of `kernel_mmio()` or `kernel_ram()` gets a span that says nothing about being incomplete.
- **Replacement**
  ```cpp
  template <usize CAPACITY>
  class PageRanges {
    public:
      auto add(PhysAddr base, u64 size) -> bool;             // rounds outward; false marks it incomplete
      auto touches(PhysAddr base, u64 size) const -> bool;   // yes to everything while incomplete
    private:
      std::array<MmioRange, CAPACITY> m_ranges{};
      usize m_count = 0;
      bool m_complete;   // starts true for MMIO, false for the RAM snapshot
  };
  ```
  `ustl::collections::StaticVec` exists, but its destructor is not trivial, so at namespace scope it would register an exit callback. A plain array is the better store here.
- **Sites**: 2 sets, 1 file. `verified`

### ARCH-18 [L] [Low] Small `bool`/`Status` + pointer functions with one or two callers
| Function | Callers | Returns instead |
|---|---|---|
| `arch::rand(usize *) -> bool` (`kernel/lib/arch/include/arch/random.hpp:13`, x86, arm, riscv) | `kernel/phys/physboot.cpp:43` | `ustl::Option<usize>`; the caller drops an uninitialised `usize entropy` |
| `debug_console_read(char *, usize, usize *) -> Status` (`kernel/platform/include/ours/platform/debug_console.hpp:17`) | `kernel/lib/syscall/src/debug.cpp:73` | `(std::span<char>) -> ktl::Result<usize>` |
| `calibrate_once(Ticks, Calibration *) -> bool` (`local_apic.cpp:521`) | `:582`, twice | `ustl::Option<Calibration>`, so a half-filled one cannot exist |
| `x86_dispatch_exception(..., ExceptionContext *) -> bool` (`faults.cpp:161`) | `:409` (passes a dummy named `unused`), `:426` | `ustl::Option<task::ExceptionContext>` |
| `make_bootstrap_area(BootstrapData **) -> PhysAddr` (`bootstrap.cpp:105`) | `mp.cpp:331` | a struct of the two |
| `parse_string` / `parse_acpi` (`kernel/arch/x86/phys/legacy_multiboot.cpp:9-33`) | `:77-88` | `ktl::Result<StringView>`, `ktl::Result<PhysAddr>` |

- For the last row, `LegacyBoot::acpi_rsdp` uses 0 for "none" (`legacy_boot.hpp:39`) and `shim.cpp:122` turns it back into an `Option`; make it an `Option`. `acpi_version` has no reader outside its own file, and its comment ("New version if 1") is wrong: 1 is stored for the OLD tag (`legacy_multiboot.cpp:83`).
- `faults.cpp` builds the exception in the frame of the interrupt path; confirm that returning it by value is elided there.
- `verified`

### ARCH-19 [L] [Low] Code patching: a hook table for one caller, a duplicate search, a silent skip
- **Where**: `kernel/lib/code_patching/code_patching.cc:18-27`, `:64-80`; `kernel/arch/x86/phys/code_patching.cpp:12-21`, `:26-27`, `:44-53`.
- **Evidence**
  - `find_blob` and `find_matching_blob` are the same function.
  - Of the four hooks, three are the same no-op, and the "null means search" fallback is never taken. There is one caller.
  - `x86_select_alternative()` runs the whole CPUID feature scan once per patch entry.
  - A blob larger than its site "means something went wrong during packaging" (`:75-80`) and is skipped with no message. The kernel then runs unpatched and nobody knows.
- **Replacement**: `apply_code_patches(entries, blobs, load_bias, applies)`, where `applies` is a constrained callable `(CaseId) -> bool` and the library does the only search; read the features once before the call and capture them. Return the applied and refused counts so physboot can log a refused one. If arm needs the write/execute/icache steps, they can return as a policy type then.
- **Sites**: 1 caller. `verified`

### ARCH-20 [L] [Low] Names in the APIC timer say something else than the code does
- **Where**: `kernel/arch/x86/lib/arch/include/arch/x86/apic/xapic.hpp:40-73`; `local_apic.cpp:205`, `:346`.
- **Evidence**: `enable_tsc()`, `disable_tsc()` and `TscMode` program the local APIC timer's LVT entry; only one of the three modes involves the TSC. `disable_tsc()` is also what `shutdown()` calls in counting mode. `setup_timer(u32, bool oneshot, bool masked)` is called twice, always with `masked == false`; the two bools can be swapped without an error.
- **Replacement**: `TimerMode`, `set_timer_mode(vector, mode)`, `mask_timer(vector)`; `setup_timer(u32 clocks, TimerMode mode)`.
- **Sites**: 7 calls of the pair, 2 of `setup_timer`. `verified`

### ARCH-21 [L] [Low] The user-copy state is decoded by its readers
- **Where**: `UserCopyState` (`kernel/arch/x86/kernel/include/ours/arch/thread.hpp:29-62`); readers `kernel/arch/x86/mm/fault.cpp:54-59`, `:70`, `:177-179`, `:230-232`; writer `kernel/arch/x86/kernel/user_copy.cpp:61-87`.
- **Evidence**: "capturing" is bit 63 clear, and the exit's address needs that bit set again. The struct documents it in ten lines and `fault.cpp:221-226` explains it again. "Inside the copy routine" is computed twice in `fault.cpp` (`:56-57`, `:177-178`).
- **Replacement**: members on the struct, with the layout unchanged because `user_copy.S` writes `resume`: `in_progress()`, `admits(VirtAddr)`, `captures_faults()`, `exit_address()`.
- **Sites**: 5 reads, 1 writer. `verified`

### ARCH-22 [D] [Low] The kernel address space keeps an active-CPU mask that no kernel path uses
- **Requirement**: a user address space must know which CPUs hold its translations. The kernel's does not: its shootdowns ask every online CPU (`arch_vm_aspace.cpp:413-418`, `:466`).
- **Current state**: `switch_context()` updates the mask for both sides on every change of address space (`:206`, `:221`), with a sequentially consistent compare-and-swap loop (`:31-41`). Kernel threads name the kernel's address space explicitly (`:230-237`), so each switch between a user thread and a kernel thread (`Scheduler::switch_context()` calls this whenever the two differ) updates that one shared word.
- **Evidence of harm**: a field that is maintained, but whose documented meaning ("the only ones whose TLB can hold a translation from it", `arch_vm_aspace.hpp:136-138`) is false for this object. All CPUs write one word on their switch path. The cost is not measured.
- **Constraints**: `destroy()` asserts that the mask is empty (`:167`), for user spaces. The ordering argument at `:185-199` covers `m_io_bitmap` too.
- **Beside it**: the comment on `VmAspace::switch_aspace()` (`kernel/mm/vm_aspace.cpp`, above the definition at `:155`) says a null address space means the kernel's. `switch_context()` panics on exactly that (`arch_vm_aspace.cpp:227-238`).
- The mechanism is `verified`; the cost is `judgement`.

### ARCH-23 [Bug] [Low] The VGA console in phys clears past the screen and loses characters
- **Where**: `kernel/arch/x86/phys/vga_console.cpp:72-77`, `:85-89`, `:57-61` with `:67`.
- **Sequence**: `activate()` loops to `COLUMNS` (80) over *lines*, of which there are 25, so it writes up to 0xBB200, past the 4000-byte page. `print_char()` at column 80 wraps and returns without drawing the character that caused the wrap: every 81st character of a long line is lost. `write()` passes foreground as background, so text is drawn in white on black over cells cleared as black on white.
- **Also**: `xpos_` and `ypos_` are `volatile` for no reason; the colour enum makes the swap possible because both parameters have one type.
- It writes only inside the VGA window, so nothing else is damaged. `verified`

## Repeated patterns

Counts are for this area, excluding tests, by grep.

| Pattern | Count | Example |
|---|---|---|
| `T *out` + `bool`/`Status` in headers | 20 or so signatures | `unwind/cfi.hpp:98`; see ARCH-8, 11, 18 |
| `usize(x)` / `static_cast<u32>(x)` on an enum instead of `std::to_underlying` | 24 on vector, line and GSI names alone | `platform/pc/interrupt.cpp:78` |
| `enum class` without an unsigned base | 9 | `paging/controls.hpp:33`, `:56`, `:62` (bitmasks on signed `int`), `machine.hpp:17`, `platform/init.hpp:17` |
| `typedef` | 7 | `ours/arch/x86/percpu.hpp:66`, `:176`; `paging/mapping_context.hpp:97`, `:152`, `:153`; `phys/aspace.cpp:21`; `arch/types.hpp:16` |
| `(void)x` / `static_cast<void>(x)` | 11 | `msr.hpp:42`; `page_table.cpp:34`, `:138` (each hides an ignored parameter) |
| Status or error printed as a number | 11 | `platform/pc/hpet.cpp:32`; `hpet.cpp:406` also says "Failed to create HPET MMIO" for every init failure |
| `sync_exec(mask, fn, void *)` with a cast back | 4 flushes in `arch_vm_aspace.cpp` (through its `shoot_down()`), 1 in `io_bitmap.cpp`, 6 elsewhere in the kernel | `arch_vm_aspace.cpp:475-486`; the interface is IPI's, so a D question for that area |
| `make_span(ptr, n)` over a leaked `new[]` | 2 | `io_apic.cpp:225-227`, `hpet.cpp:297-302` |
| `memset` on a typed object | 2 | `bootstrap.cpp:118`, `task/thread.cpp:86`; both are fresh raw memory, `= {}` after `std::construct_at` says it better |
| `constexpr T const` | 1 | `local_apic.cpp:123` |
| Misspelled names | 3 | `Virtualizatoin` (`interrupt.hpp:36`), `lond_mode_cs` (`bootstrap.hpp:37`), `EALY_IDT_ENTRIES` (`asm.hpp:100`, `gdt.S:26`) |

Also a naming fix with a wrong value: `IrqVec::VmmCommunicationException = 31` (`interrupt.hpp:38`) is the same number as `IretException`. `#VC` is vector 29, so a real one does not match the `#VC` case at `faults.cpp:257`.

`ccrt::Registry` (`runtime.cpp:131-190`) unlocks by hand on three paths, and `finalize()` copies a record into four locals. A local scoped lock and a `take(scope)` returning a `Record` would be shorter. The library has no ustl dependency (`kernel/lib/ccrt/BUILD.gn:18-21`), so the gain is small.

## Deliberate, keep

- Structs fixed by hardware or assembly with offset asserts: `X86Tss`, `BootstrapData`, `X86UserCopyRet`, `IrqFrame`, `SyscallFrame`. Macros shared with `.S` files.
- `RUN_FAULT_HANDLER` inside the resume address: one store arms the copy, and it is asserted at compile time.
- `X86PageTableImpl` as CRTP, `NoDeposits`/`TableDeposits`, levels as template arguments, `X86Pte`'s `may_alias`.
- Two page-table engines: the user's decision D1, `.agents/tasks/archive/2610/x86-page-table-crtp/DESIGN.md`.
- `IOAPIC_CHIP` as a constexpr `ControllerOps`; the CpuLocal template-copy rule in `ApicTimerEvent`.
- `UndoOnFailure` with `SkipIfExisting` unmapping skipped entries: documented in `paging/controls.hpp:22-24`.
- `ccrt::Guard`'s raw bytes and `__atomic` builtins (Itanium ABI, no dependencies). Its spin loops without a pause are fine that early.
- `unwind::Cursor`'s "poison, then check once" design and the `DW_*` names.
- Spin counts instead of time in `wait_for_jiffies()`: no clock exists yet.
- `WEAK_LINK` NUMA defaults. `XAPIC` beside `XAPIC_STORAGE`: recorded in `docs/repairs/260909/x86-apic.md` #2.

## Questions about scaffolding

Nothing here is proposed for deletion.

1. The phys engine's `unmap`, `protect`, `map_frames` and deposits are used only by tests; phys calls only `map` (`kernel/phys/aspace.cpp:32`, `:54`, `:57`). `RESULT.md:59` of the page-table task leaves pruning to the user. Is it decided?
2. `paging/mapping_context.hpp`: `num_travelled`, `num_mapped`, `set_cursor`, `consumed_range`, `take`, `MappingAddress` have no user. Planned?
3. `Pic::{issue, remap, mask, unmask, mask_all, unmask_all}` have no caller; only `disable()` is used. If they stay, `PIC_EOI` must be 0x20: 0x10 (`platform/pc/pic.cpp:15`) starts a re-initialisation of the PIC.
4. `kernel/lib/arch`'s `arch/options.hpp` and `paging/options.hpp` include `ustl/util/pack_options.hpp`, which does not exist, and nothing includes them, so they do not show as broken. Meant for later?
5. Declared, not defined or not used: `cpu_relax`, `is_hpet_enabled`, `hpet_enable`, `hpet_disable`, `HPET_CLKEVT` (recorded, 260903 #7), `init_apic_deadline_tsc`, `platform_set_oneshot_timer`, `current_mono_ticks`, `code_patching/patcher.hpp`.
6. `m_pcid` is always `INVALID_PCID`, yet branched on at `arch_vm_aspace.cpp:208`; `mark_accessed()` and `init_ept()` answer "not supported"; `X2APIC_ENABLED` (`local_apic.cpp:28`) is never set. Which are next?
7. `srat.cpp:183-194` fills static `APICIDS` and `CPUS` arrays that nothing in the file reads back after filling. Who is meant to read them?

There is no Fair code in this area.
