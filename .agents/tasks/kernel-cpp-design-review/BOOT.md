# kernel-cpp-design-review: BOOT: kernel/phys, kernel/lib/{obi,acpi,kelfload,logz4,lz4,libc,crashlog}

Paths are relative to the repository root.
Nothing was built or run. The one binary check (BOOT-1) reads an existing `vmours` with `llvm-objdump`.

## Coverage

- **Read fully**: every `.cpp`/`.hpp` of `kernel/phys` (with `lib/bootmem`, `lib/bootshim`, `lib/multiboot`), `kernel/lib/obi` (headers and `cli/`), `kernel/lib/{acpi,kelfload,lz4,crashlog,libc}`, `kernel/lib/logz4/kernel.cpp`. As context: the phys part of `kernel/arch/x86/phys` (`memory`, `aspace`, `handoff`, `serial_console`, `legacy_multiboot`, `code_patching`, `bootshim/shim.cpp`, `gdt.S`).
- **Partly read (callers, contracts)**: `kernel/top/handoff.cpp`, `kernel/top/boot_options.cpp`, `kernel/lib/userabi/src/userboot.cpp`, `kernel/mm/init_{pmm,vmm}.cpp` (grep), `kernel/arch/x86/phys/start64.S`, `system/lib/bootfs`, `system/lib/eftl` (load policy, relocation catalog).
- **Skimmed only by grep**: test and fuzz sources of these libraries (except `tests/boot_obi_test.cpp`, read in part).
- **Not opened**: `kernel/arch/x86/phys/{vga_console,topology}.cpp`, most `.gn/.gni/.py/.ld`.
- `kernel/products` and `kernel/scripts` contain no C++.

## Shape of the subsystem

- `bootshim` (`shim.cpp`) turns Multiboot2 into `LegacyPlatformInfo`, loads item 0 of the OBI container (physload) with `ElfImage` and calls it.
- `physload` (`obi_main`) owns the phys runtime: `BOOTMEM`, `ASPACE`, `HANDOFF`, `BOOT_OPTIONS`, the consoles. `MemoryProvisioner` fills `BOOTMEM`; `ModuleLoader` materializes the kernel package and loads the next module, which binds to those globals by symbol.
- `physboot` finds the kernel through `KernelPackageLoader`, places it with `ElfImage`, patches it, builds the kernel's mappings in the same `Aspace`, completes `HANDOFF` and jumps.
- `obi::ContainerView` validates a container once per construction and hands out `ItemView`s; `phys::BootObi` puts the boot contract on top. The kernel reuses both.
- `bootmem::PhysicalMemory` owns two sorted fixed-size tables, usable regions and typed reservations. Its access pattern is a cold linear walk of at most 100 entries on one CPU, so a plain array of structs is right and there is no layout finding.
- `kelfload::Loader` lays an ELF out in a VMO and maps it by segment, for userboot and the vDSO only.
- `kernel/lib/logz4/kernel.cpp` is the kernel's COM1 sink, with a per-CPU `WriteAccount`.

## Findings

### BOOT-1 [Bug] [Medium] In the kernel, a pure virtual call returns instead of stopping
- **Where**: `kernel/lib/libc/cpp_dependencies.cpp:9-10`, linked through `kernel/kernel/BUILD.gn:11`.
- **What**: `auto __cxa_pure_virtual() -> void {}` has an empty body. The panicking definition in `kernel/lib/ccrt/src/itanium.cpp:95` is inside `#if defined(PHYS_ENVIRONMENT)`, so only the phys images get it. User programs get one that traps (`system/lib/ort/src/cpp_dependencies.cpp:60`).
- **Evidence** (verified): in `out/bringup.x86/kernel_x86.dbg.0/obj/kernel/products/bin/vmours`, `__cxa_pure_virtual` disassembles to a single `retq`. 179 aligned 8-byte words in that file hold its address, which is what unfilled vtable slots look like.
- **Failing sequence**: a base constructor or destructor calls, directly or through a helper, a virtual the base leaves pure. The slot points at the `retq`, so the call returns with whatever `%rax` held. A `Status` or a pointer read from it is garbage, and the kernel runs on. I did not find a present caller that does this.
- **Replacement** (local; 1 definition, no call sites):
  ```cpp
  // before
  auto __cxa_pure_virtual() -> void {}
  // after
  [[noreturn]] auto __cxa_pure_virtual() -> void { ours::panic("pure virtual call"); }
  ```
  `_purecall` beside it is the MSVC spelling; see Questions.

### BOOT-2 [Bug] [Medium] A firmware map that already reserves the VGA hole panics the boot
- **Where**: `kernel/phys/memory.cpp:49-50`, `kernel/arch/x86/phys/memory.cpp:23-28`, `kernel/phys/lib/bootmem/include/bootmem/physical_memory.hpp:128-133`.
- **What**: every non-Available Multiboot entry becomes a `FirmwareReserved` reservation. `arch_init_memory()` then reserves `[0xB0000, 0xC0000)` as `Peripheral` and panics unless that returns `Ok`. `reserve()` answers `AlreadyExists` for any overlap with another type.
- **Failing sequence** (verified by tracing, not run): the firmware reports a reserved range covering part of the hole, for example `[0xA0000, 0x100000)`. `detect()` registers it as `FirmwareReserved`; `install()` calls `arch_init_memory()`; `reserve(..., Peripheral)` returns `AlreadyExists`; "Failed to reserve VGA memory". The range was already kept off the allocator, so the panic protects nothing.
- **Why it is not seen**: the dev images boot today, so QEMU's map evidently leaves the hole out. How common the other shape is on real machines is judgement.
- `reserve_crashlog()` (`memory.cpp:135-140`) meets the same refusal and treats it as non-fatal.

### BOOT-3 [Bug] [Medium] RAM is mapped before it is page-aligned, so an unaligned usable region panics
- **Where**: `kernel/phys/memory.cpp:151-152`, `kernel/arch/x86/phys/aspace.cpp:40`, `kernel/phys/aspace.cpp:92-134`, `kernel/lib/arch/include/arch/paging/mod.hpp:115-118`.
- **What**: `install()` runs `arch_init_memory(aspace)`, which calls `map_usable_ram()`, and only afterwards `trim_usable(PAGE_SIZE)`. `map_usable_ram()` passes each region's raw base to `map_identically()`, and the paging code refuses a `va` or `pa` that is not page-aligned.
- **Failing sequence** (verified by tracing, not run): the firmware reports an Available region that starts at `0x100400`. `map(0x100400, ...)` returns `MapError::InvArgs` and `aspace.cpp:100` panics. An unaligned end does not fail; the division by `PAGE_SIZE` drops the tail.
- **Also here**: that panic's text is `"Identically map {} pages"` with the error name as the argument, so it prints "Identically map InvArgs pages".

### BOOT-4 [Bug] [Low] `obit` turns unknown names into a valid but wrong item
- **Where**: `kernel/lib/obi/cli/modify.cpp:66-86`, `kernel/lib/obi/cli/pack.cpp:106-110`, `pack.cpp:308-393`.
- **What**: `modify add` starts from `Data`/`Raw`, and its if-chains have no final `else`. `pack` maps every `--files-type` other than `bootfs` to `StorageKernel` named "kernel". An unrecognised response-file line, or a `--files`/`--type=...` with nothing after it, is skipped without a message.
- **Failing sequence** (verified by tracing): `obit modify add in.obi out.obi memory:data:memconfig:map.bin` succeeds and writes `Data/Raw`, because `memconfig` is not a spelling it knows. At boot `package.find("memory")` finds the item, `MemoryConfigView::from()` returns `BadType`, and physload panics (`memory.cpp:82-86`). A build-time typo becomes a boot panic.
- **Exposure**: GN emits only spellings `pack` knows (`build/obi/obi_input.gni:50`), and no test mentions `modify`.
- **Replacement** (local; 3 lookups):
  ```cpp
  struct TypeName { std::string_view name; obi::ItemType type; };
  constexpr auto TYPE_NAMES = std::to_array<TypeName>({{"executable", obi::ItemType::Executable}, /* ... */});
  auto parse_type(std::string_view) -> std::optional<obi::ItemType>;   // nullopt: print the token, exit 2
  ```
  The `--entry=` accumulator (`pack.cpp:359-391`) is two `thread_local static`s used as loop state. A local `std::vector<std::string>` flushed when the next argument is not `--entry=` says the same thing.

### BOOT-5 [Bug] [Low] kelfload's program-header bound check can wrap
- **Where**: `kernel/lib/kelfload/src/loader.cpp:99-104`, and the unchecked re-read at `141-144`.
- **What**: `at = header.phoff + index * header.phentsize`, then `if (at + sizeof(phdr) > bytes.size())`. Both sums are `u64` and unchecked. `phdr.vaddr + phdr.memsz` (109) can wrap as well. The ELF magic and `phentsize` are not checked here.
- **Failing sequence** (verified by arithmetic): `phoff = 2^64 - 48`, `phnum = 1`. `at + 56` wraps to 8, the check passes, and `memcpy` reads from 48 bytes before the file.
- **Bound on the harm**: both callers (`kernel/lib/userabi/src/userboot.cpp:698`, `880`) pass files out of the boot image, so this needs a damaged image. Images carry no checksum today (`docs/repairs/260925/obi.md` #1).
- **Replacement** (local; 2 reads become 1 helper):
  ```cpp
  // each caller refuses NONE with the existing log line
  auto program_header(Bytes file, Elf64Header const &header, u16 index) -> ustl::Option<Elf64ProgramHeader> {
      auto const offset = usize{index} * header.phentsize;          // u16 * u16, cannot wrap
      if (header.phoff > file.size() || offset > file.size() - header.phoff ||
          sizeof(Elf64ProgramHeader) > file.size() - header.phoff - offset) {
          return ustl::NONE;
      }
      /* memcpy from file.data() + header.phoff + offset */
  }
  ```

### BOOT-6 [D] [High] `ElfImage` has stages that only a comment orders
- **Requirement**: an ELF image is parsed, placed at a physical address, relocated for a virtual one, then mapped or searched for sections. Each step needs the results of the ones before it.
- **Current state**: one object with two-phase `init()`; "placed" is `m_pa_load != 0`. The order is prose (`kernel/phys/include/ours/phys/elf_image.hpp:69-74`, `123`).
  - `section()` checks both facts (`elf_image.cpp:342`).
  - `relocate()` checks only that a file was parsed (`144`), then builds `MappedMemory` over `m_pa_load` (`153`).
  - `fix_mapping()` checks nothing (`elf_image_mapping.cpp:248-252`).
  - `init()` resets the file and the plan, but not `m_pa_load` or `m_va_load` (`66-86`).
  - `m_va_load` is written (`165`) and never read.
- **Evidence of harm** (verified as representable; no present caller does it):
  - `init(); relocate(base)` applies the relocations to physical address 0 onward and returns `Ok`.
  - `init(); fix_mapping(...)` maps the kernel's virtual range onto physical 0 and returns `Ok`.
  - `init(a); load_at(p); init(b); section(".x")` reads `b`'s section offsets out of `a`'s bytes.
- **Constraints**: `init`, `load_at`, `relocate`, `fix_mapping` are `PHYS_EXPORT`, so physboot binds them by symbol. boot-shim links `elf_image.cpp` without the mapping half. There is no heap. The three users take different paths: shim load/relocate, module load/section/bind/section, kernel load/relocate/patch/map. Physical 0 is a real address in this tree (`system/public/ours/types.hpp`).

### BOOT-7 [D] [Medium] The next module reaches the same state by two routes
- **Requirement**: a phys module needs physload's allocator, address space and options, plus the facts of this one load.
- **Current state**: `init.hpp:25-30` and `boot_options.hpp:91-92` export `BOOTMEM`, `HANDOFF`, `ASPACE`, `BOOT_OPTIONS`. `PhysLoadHandoff` (`kernel/phys/physload.hpp:23-48`) also carries `bootmem`, `aspace`, `boot_options`, `acpi_rsdp`, filled at `physload.cpp:123-131`. The struct's own comment (19-22) says it "holds only what is specific to one load".
- **Evidence of harm** (verified by grep): nobody reads `handoff.bootmem`, `.aspace` or `.acpi_rsdp`. physboot takes its options from the handoff (`physboot.cpp:258`, `274`) and everything else from the globals (`126`, `155`, `290`). `acpi_rsdp` is stored twice (`physload.cpp:49`, `131`) and the kernel reads the `HANDOFF` copy, so a write to the other one changes nothing and nothing reports it. `aspace` is documented as "may be nullptr", a state physload never produces.
- **Constraints**: the struct is what `PHYS_MODULE()` entries receive. The build-ID check allows its layout to change freely. `arch_on_phys_load_handoff()` receives it too.

### BOOT-8 [D] [Medium] `Handoff` is a half-filled global for most of its life, and `verify()` cannot tell
- **Requirement**: the kernel must refuse a handoff that phys did not finish.
- **Current state**: `HANDOFF` is static. physload writes `uart` and `acpi_rsdp` (`physload.cpp:46`, `49`); physboot writes `mem.*` and `boot_package` (`physboot.cpp:290-301`). `magic` is a default member initialiser (`handoff.hpp:115`), so it is right before any field is. `verify()` (`111`) checks the magic, a non-empty `ranges`, and `boot_package.valid()`.
- **Evidence of harm** (verified): these pass `verify()`:
  - `mem.mappings` empty, though `kernel/mm/init_vmm.cpp:181` builds the kernel's own regions from it;
  - `mem.kernel_load_addr == 0`, though `kernel/mm/init_pmm.cpp:149` takes it as the kernel's physical base;
  - `kernel_storage.present == false`, because `BootPackageHandoff::valid()` (`kernel_package_handoff.hpp:74`) accepts an absent one. That surfaces only in `kernel_package()` as `NotFound` (`kernel/top/handoff.cpp:100-102`), when userboot starts. The only producer always sets it (`kernel_package_loader.cpp:84-88`).
- **Constraints**: one page at most, read through the physmap after the CR3 switch, produced by two separately linked images. `fake-kernel` reads the same layout.

### BOOT-9 [D] [Medium] "This image was validated" is kept nowhere, so each boot validates it at least six times
- **Requirement**: the container and the BootFS in it are untrusted once, then unchanged until userboot takes them.
- **Current state**: `ContainerView::from()` validates every item and walks the whole LZ4 stream of each compressed one (`container_view.hpp:211-221`). It is constructed at `shim.cpp:53`, `physload.cpp:61`, and in the kernel by `boot_package_from_handoff()` for `setup_handoff()` (`kernel/top/handoff.cpp:57`), `setup_options()` (`kernel/top/boot_options.cpp:158`), `collect_user_options()` (`userboot.cpp:221`) and `kernel_package()` (`userboot.cpp:1210`). userboot does its own afterwards.
- The materialized BootFS repeats it: `ModuleLoader::init()` builds and drops a `KernelPackage` (`module_loader.cpp:66-73`), `load()` parses the same bytes again (`77-83`), then `KernelPackageLoader::init()` (`32`) and `KernelPackage::view()`. That parse is quadratic in the file count (`docs/repairs/261004/bootfs.md` #1).
- **Evidence of harm** (verified by call sites, cost not measured): reading a command line of a few bytes costs a full pass over the compressed kernel package, twice in the kernel. With checksums on (260925/obi.md #1), each pass adds two bitwise CRCs over the payload (`checksum.hpp:17-31`).
- **Constraints**: four address-space situations (shim, phys, kernel physmap, user mapping) hold different pointers to the same bytes. `take_boot_image()` ends the kernel's right to read. A view is not owning.

### BOOT-10 [D] [Medium] One item, two lookup rules, and a malformed one is sometimes silent
- **Requirement**: a baked-in memory map or command line is either used or reported.
- **Current state**: `MemoryProvisioner::detect()` finds the map by the name `"memory"` and panics if it is malformed (`memory.cpp:70-86`). `BootObi::memory_config()` finds it by type and format and skips a malformed one (`boot_obi.hpp:117`, `128-147`); it has no caller. `BootObi::command_line()` uses the skipping rule.
- **Evidence of harm** (verified):
  - A correct `MemConfig` item under any other name is ignored, and the Multiboot map is used without a word.
  - A `Config/Raw` item with a stray NUL or invalid UTF-8 is skipped (`command_line_view.hpp:56-61`): physload boots with defaults (`physload.cpp:78`) and so does the kernel (`kernel/top/boot_options.cpp:159-162`). The same text typed in GRUB panics (`physload.cpp:86-89`).
- **Constraints**: `find_view`'s comment (`boot_obi.hpp:124-127`) states the silent rule as intended. `obit` already writes the name "cmdline". An absent item is legal for both.

### BOOT-11 [D] [Medium] `MemoryProvisioner`'s order lives in its caller and its comment
- **Requirement**: discovery, then every reservation, then anything that allocates.
- **Current state**: five public methods, `detect`, `reserve_boot_image`, `reserve_package`, `reserve_crashlog`, `install`, called in order by `physload.cpp:101-106`. The class comment says "the four steps run in this order and no other" (`memory_provisioner.hpp:25`). The object holds only a `BootMem &` and has no record of how far it got. `install()` also writes the global `ASPACE`.
- **Evidence of harm** (verified): `install()` before `reserve_package()` compiles, and page tables can then be placed on the OBI package. BOOT-2 and BOOT-3 are both ordering faults inside this sequence.
- **Constraints**: the arch hook allocates; the crash-log step has to come after the other two so that an overlap is refused (`memory_provisioner.hpp:47-50`); `install()` accepts a null aspace.

### BOOT-12 [D] [Low] An allocation after the memory-map snapshot
- **Requirement**: `physboot.cpp:283-285` says "every bootmem allocation has to happen before snapshot_memory_map() or the kernel never learns the range is taken".
- **Current state**: the snapshot is taken at `physboot.cpp:291`. `arch_handoff_to_kernel()` then allocates a `MemoryType::Handoff` page for the CR3 trampoline (`kernel/arch/x86/phys/handoff.cpp:35-49`).
- **Evidence of harm** (verified): the kernel's map calls that page Free although its reservation says Handoff. It is harmless today, because nothing uses the page after the jump. What is wrong is that the rule is broken on the only shipped path and nothing checks it.
- **Constraints**: the page must be mapped at the same address under both roots; arch code reaches it only through the global.

### BOOT-13 [D] [Low] The image phys is standing on is not reserved
- **Requirement**: memory in use is off the allocator.
- **Current state**: physload and physboot run on the shim's `EARLY_STACK` (`kernel/arch/x86/phys/gdt.S:33-42`), and `LegacyPlatformInfo` and its ranges live in the shim's frame (`shim.cpp:104-127`). Phys reserves its own image, the package, the crash log and the VGA hole (`memory.cpp:106-142`, arch `memory.cpp:24`), not `[__executable_start, __executable_end)` of the shim.
- **Evidence of harm** (latent): only top-down placement keeps an allocation off the live stack. With little RAM the kernel image or page tables can land on it. The kernel is not exposed, since it switches to its own stack in `kernel/arch/x86/kernel/start.S:34`. `docs/repairs/261003/x86-phys.md` #1 records the same gap for the Multiboot block, not for the shim.
- **Constraints**: only the shim knows its own extent; physload is arch-neutral.

### BOOT-14 [D] [Low] kelfload: the image and the file it came from are paired by the caller
- **Requirement**: `map_segments()` must get the file `load()` laid out.
- **Current state**: `ImageVmo` does not name its file; the rule is a comment (`kelfload/loader.hpp:66-68`). Callers keep the pair by hand: `SharedVdso {image, file}` (`userboot.cpp:134-139`) and the same local passed twice (`698`, `702`). `load()` fills `out` in steps (`loader.cpp:121`, `131`, `164-165`).
- **Evidence of harm** (verified as representable): another file maps its protections over this image's bytes, a text range writable for instance, and returns `Ok`. After a failed `load()`, `out` holds a span and perhaps a VMO but no base; both callers discard it.
- **Constraints**: `KernelHandle`'s move is not `noexcept`, which is why `SharedVdso` avoids `ustl::Option` (`userboot.cpp:141-144`). The vDSO is laid out once and mapped many times.

### BOOT-15 [L] [Medium] `BootObi::from()` finds the kernel package, forgets it, and searches again
- **Where**: `kernel/phys/include/ours/phys/boot_obi.hpp:35-53`, `85-96`; third copy in `kernel/lib/obi/cli/pack.cpp:263-279`.
- **What**: `from()` proves there is exactly one `StorageKernel` item and keeps only the container. `kernel_package_item()` rescans and returns a `Result` with a `NotFound` that cannot happen.
- **Replacement** (3 callers of `kernel_package_item()`: `boot_obi.hpp:102`, `module_loader.cpp:55`, `kernel/top/handoff.cpp:94`):
  ```cpp
  // before: explicit BootObi(obi::ContainerView);        auto kernel_package_item() const -> KernelPackageItemResult;
  // after:  BootObi(obi::ContainerView, obi::ItemView);  auto kernel_package_item() const -> obi::ItemView const &;
  ```
  Each caller drops an error branch. `BootObi` is a value read by the kernel too, so if its accessor counts as an interface change this belongs under D.

### BOOT-16 [L] [Medium] Reading an item of a validated container returns an error nobody can get
- **Where**: `kernel/lib/obi/include/obi/container_view.hpp:276-284`.
- **What**: `from()` has checked every descriptor, so `item(i)` fails only for `i >= item_count()`. Every production loop is bounded by `item_count()` and still handles the error.
- **Evidence** (verified): the loops are `boot_obi.hpp:37`, `86`, `132`; `container_view.hpp:294`; `cli/common.hpp:129`; `cli/list.cpp:39`; `cli/pack.cpp:176`, `264`; `cli/modify.cpp:32`, `138`; `cli/tree.cpp:228`; `kernel/lib/userabi/userboot/userboot.cpp:202`. Their dead branches disagree: some `continue`, some print, some return 1 silently.
- **Replacement** (12 loops):
  ```cpp
  // before
  for (usize i = 0; i < c.item_count(); ++i) { auto const item = c.item(i); if (item.is_err()) {...} use(item.unwrap()); }
  // after
  auto items() const { return std::views::iota(usize{0}, item_count())
                            | std::views::transform([this](usize i) { return item_at(i); }); }
  for (auto const item: c.items()) { use(item); }
  ```
  Keep the checked `item(index)` for an index from outside. Check that libc++'s `<ranges>` views are acceptable in phys; otherwise a small iterator does it. `cli/common.hpp:126-146` (`find_item`) repeats `ContainerView::find()` and can map its result.
- **Same shape**: `MemoryConfigView::range(i)` validates lazily (`memory_config_view.hpp:41-54`), so `memory.cpp:89-100` registers some ranges before meeting a bad one. Validating in `from()` makes the loop error-free.

### BOOT-17 [L] [Medium] The LZ4 sequence grammar is written out four times
- **Where**: `kernel/lib/obi/include/obi/compression.hpp:63-133` and `135-214`; `kernel/lib/lz4/src/lz4.cpp`, sizing (`27` on) and decoding.
- **What**: `decompressed_size()` and `decompress()` repeat the token walk, and the 255-extension loop appears four times (75, 113, 151, 191). A bounds fix in one has to be found in the other, and `decompressed_size()` exists to predict `decompress()`. `kernel/lib/lz4` is a third and fourth copy behind `void *`/`isize` with 0/-1 sentinels. Its only users are `obi/test/lz4_wrapper_smoke.cpp` and `obi/fuzz` (verified by grep).
- **Replacement** (local to one header; 2 public functions keep their signatures):
  ```cpp
  struct Sequence { Bytes literals; usize match_offset; usize match_length; };   // match_length 0: last one
  class SequenceReader { auto next() -> ustl::Result<ustl::Option<Sequence>, Status>; };
  // decompressed_size(): sum the lengths; decompress(): copy them
  ```
  Decode speed matters here, so measure before and after. The `% offset` per match byte (210, `lz4.cpp:142`) is already `docs/repairs/261003/obi.md` #1; do both together.

### BOOT-18 [L] [Medium] The usable-minus-reservations walk is written three times
- **Where**: `physical_memory.hpp:361-396` (`snapshot`), `451-496` (`visit`), `668-703` (`find_free`).
- **What**: the same two-level walk with the same three subtle conditions (`end <= cursor`, `base >= end`, the tail). A mistake in one makes the allocator and the map it reports disagree.
- **Replacement** (3 bodies, no public change): a private `template <typename Visitor> auto walk(MemoryRegion const &usable, PhysAddr start, PhysAddr end, Visitor &&) const -> bool` that yields `(Range, MemoryType)` runs, `Free` included. `snapshot` emits all of them; `visit` and `find_free` keep the `Free` ones.
- **Also local**:
  - The `void *` visitor overload (`439`) is called only by the template beside it (`500-513`); no other caller passes a context pointer (verified by grep). The template can hold the body, and `MemoryVisitor` goes.
  - `min_value`/`max_value` (`538-545`) are `std::min`/`std::max`. The hand-shifted inserts and erases (`162-164`, `290-292`, `587-622`) are `std::shift_left`/`std::shift_right` over a span of the live prefix.
  - `align_up` with its out-parameter (`553`) reports overflow, which `ustl::round_up` does not: make it return `ustl::Option<PhysAddr>`, not `round_up`.

### BOOT-19 [L] [Low] `Aspace` has four fields without initialisers and an encoded "no bounds"
- **Where**: `kernel/phys/include/ours/phys/aspace.hpp:122-125`, `kernel/phys/aspace.cpp:65-90`.
- **What**: `Aspace aspace;` (`physload.cpp:97`) leaves all four indeterminate. On x86 `init()` returns before writing `m_upper_pgd` (`50-52`), which `upper_pgd()` still returns. "Unbounded" is `lower >= upper`, tested twice (`aspace.cpp:67-72`), and reads those same fields. x86 sets the bounds before `init()` (`arch/x86/phys/aspace.cpp:26`); an arch that does not would read indeterminate values (judgement: none exists yet).
- A failed page-table allocation is `PhysAddr{}`, checked only by `DEBUG_ASSERT` for the two roots (`48`, `58`).
- **Replacement** (2 `set_allocation_bounds` calls, 1 reader):
  ```cpp
  PhysAddr m_lower_pgd{};  PhysAddr m_upper_pgd{};
  ustl::Option<bootmem::Range> m_allocation_bounds;    // NONE: anywhere in BootMem
  ```
  Likewise `start`/`end`/`has_range` in `map_usable_ram()` (`aspace.cpp:106-108`) is one `ustl::Option<bootmem::Range>`. `typedef` at `aspace.hpp:54` becomes `using`.

### BOOT-20 [L] [Low] Relocation and section constants are bare numbers, chosen at run time
- **Where**: `kernel/phys/elf_image.cpp:51-62`, `273-287` (types), `92` (`e_type == 3`), `223` (`0xfff1`), `365` (`0x2`).
- **What**: both type functions switch on `e_machine`, although `LoadPolicy` admits only `TARGET_ELF_MACHINE` (`elf_image.hpp:141-157`), so all but one arm is unreachable in any given image. `eftl::elf::SectionFlags::Alloc` exists (`eftl/elf/enums.hpp:230`). eftl's relocation catalog holds names as strings, so there is no enum to reuse.
- **Replacement** (2 functions, 2 call sites):
  ```cpp
  template <eftl::elf::Arch> struct RelocationTypes;
  template <> struct RelocationTypes<eftl::elf::Arch::X86_64> {
      static constexpr u32 RELATIVE = 8;
      static constexpr std::array SYMBOLIC{u32{1}, u32{6}, u32{7}};   // 64, GLOB_DAT, JUMP_SLOT
  };
  ```
  A new architecture then fails to compile instead of returning `false` for every relocation. This is not the `RelativeRelocationPass` rejected in `.agents/tasks/archive/2609/phys-oop-redesign/RESULT.md`.

### BOOT-21 [L] [Low] C-shaped parameters with a direct replacement
- `SymbolBinder` (`elf_image.hpp:32-35`): `void *context` plus function pointer. The one instance passes `nullptr` and forwards to `resolve_export()` (`module_loader.cpp:144-149`). `relocate_and_bind()` is not exported. Its comment argues for the shape from dynamic binding, but the callee needs no context: `using SymbolResolver = auto (*)(std::string_view) -> void const *;`. 1 call site.
- `register_range(..., bool *added_usable)` (`memory.cpp:24-46`): the caller holds the range, so `added_usable = added_usable || range.type is Ram` after `Ok` needs no out-parameter. 2 call sites.
- `parse_number(text, u64 &)`, `parse_region(text, u64 &, u64 &)` (`boot_options.cpp:26-63`): return `ustl::Option<u64>` and `ustl::Option<Region>`. Today a bad base still overwrites `m_crashlog_size` (62, 88); harmless only because the caller panics. 3 calls. "No region" as size 0 is then an `Option` as well (`boot_options.hpp:85-87`; reader `memory.cpp:124-128`).
- `LegacyPlatformInfo::memory_ranges`/`memory_range_count` (`legacy_platform_info.hpp:26-27`): `shim.cpp:123-124` takes the pointer from the translator and the count from another object, and `physload.cpp:98-100` rebuilds the span. The struct already carries a `string_view` across the same boundary, so `std::span<obi::MemoryRange const>` is equally safe. 1 writer, 1 reader.
- `ContainerView::from(data, size)` and `multiboot::View::from(data, size)`: 8 non-test calls split a span to pass it.
- `KernelPackageLoader::init()` (`kernel_package_loader.cpp:44-51`, `55-63`, `66-75`) writes join/find/`is_err`/`is_none`/`file_data` three times, and `module_loader.cpp:86-105` has the ladder twice more. The two optional lookups also treat a path too long for the buffer as "file absent". One local `optional(name) -> ustl::Result<Bytes, Status>` (empty: absent) replaces two of them.

### BOOT-22 [L] [Low] `SerialLogger::write()` pairs the interrupt save and restore by hand
- **Where**: `kernel/lib/logz4/kernel.cpp:156` and `180`.
- **What**: the tree's rule is a scope, and `arch::AutoInterruptDisabler` (`kernel/lib/arch/include/arch/auto_interrupt_disabler.hpp:10`) only saves and restores the flags, so it works before `CpuLocal` too. The function has one exit today; the scope keeps a later early return from leaving interrupts off.
- **Replacement** (1 site): `arch::AutoInterruptDisabler const no_interrupts;` at 156, and delete 180. The account is still written before the restore.
- **Also here**: the normal-mode spin (`213`) lacks the `arch::spin_hint()` the panic path has (`230`). The lock's unfairness is recorded in `docs/repairs/261008/kernel-lib-logz4.md` #2.

## Repeated patterns

| Pattern | Count | Example | Sweep to |
|---|---|---|---|
| Status printed as a number, `static_cast<u32>(status)` | 44 lines in `kernel/phys`, `kernel/arch/x86/phys`, `obi/cli` | `physload.cpp:58` | `to_string(status)`, already used at `aspace.cpp:100`. "Invalid OBI package: 13" has to be looked up; the name does not |
| Private power-of-two test | 4 | `container_view.hpp:347`, `physical_memory.hpp:528`, `package_builder.hpp:52`, `legacy_memory.hpp:95` | `std::has_single_bit` |
| Private `align_up` that `ustl::round_up` covers | 4 | `build_id_note.cpp:20`, `multiboot/view.hpp:262`, `package_builder.hpp:210`, `acpi/src/table_export.cpp:13` | `ustl::round_up`. It traps on a bad alignment, so check that each input is validated first |
| `ItemSource` copied field by field from an `ItemView` | 3 | `pack.cpp:182-190`, `modify.cpp:39-47`, `148-156` | one `source_from(ItemView)`; a new field is otherwise lost in one of three |
| `add_item`, or print and return 1 | 8 | `pack.cpp:135`, `168`, `191`, `235`, `385`; `modify.cpp:48`, `104`, `157` | one helper |
| Enumerator to integer by `static_cast<u32>` in flag tests | 5+ | `container_view.hpp:143`, `223`, `235` | `std::to_underlying`, or `USTL_ENABLE_ENUM_BITMASK` as `handoff.hpp:32` does |
| COM1 port and transmit loop | 3 loops; the port is spelled in 7 non-test files | `logz4/kernel.cpp:161-166`, `serial_console.cpp:14-20`, `39-45` | one `arch::x86` UART write; the emergency path must stay free of globals |
| Character copy loops | 3 | `boot_options.cpp:18-20`, `kernel_package_loader.cpp:16-22` | `std::ranges::copy` |

Three of the eight `add_item` sites (`pack.cpp:191`, `modify.cpp:48`, `157`) disappear with the row above it.

Small and unmeasured: the kernel image is cleared up to three times before it is filled (`physboot.cpp:62`, `elf_image.cpp:101`, then each segment's `.bss` at `131`). The clear at 101 covers the third, and all but the page-rounded tail of the first.

Stale comments met on the way: `init.hpp:67-69` calls the `arch_detect_memory` default a no-op, but `memory.cpp:56-66` registers the ranges; `memory_provisioner.hpp:25` says four steps, there are five; `console.hpp:36-37` speaks of `write()` defaults, but `write` is pure virtual.

## Deliberate, keep

- `ElfImage::MappingRecorder`, a function pointer plus context: `fix_mapping()` is exported by symbol, and a template has no symbol (`elf_image.hpp:58-67`).
- `multiboot2.hpp`: a C header shared with assembly. ACPI packed structs: wire layout.
- `PhysModule` record, the linear scan in `exports.cpp`, `hex_encode_build_id`'s 0 for "none": documented.
- `SerialLogger`'s own test-and-set lock: it runs before `CpuLocal`, which `SpinLock` needs. `WriteAccount`: per-CPU counters with one writer each, the right data-oriented shape for its access pattern.
- `MemoryType` as one enum rather than a flag and a purpose; the typed merge rule in `reserve()`.
- `SegmentMapper` as a friend class: keeps mapping code out of boot-shim.
- `kelfload`'s local ELF structs: documented at `loader.cpp:22-27`.
- `crashlog::Writer`/`seal()`: magic written last behind a signal fence, span in, `Option` out.
- `acpi::TableSet` holding an RSDT and an XSDT pointer: two constructions, one reader (`table_set.cpp:129`, `138`, `150`), all private. A sum type would not remove a reachable mistake. `PhysMapper` and `Console` as virtual interfaces: existing, cold path.
- `libcxx.cpp` beside `libcxx_format_glue.cpp`: separate for a link reason stated in `kernel/lib/libc/BUILD.gn`.
- `join_path`, `own_build_id`, `parse_acpi` as free functions: settled in the phys-oop-redesign result.

## Questions about scaffolding

1. `Aspace::query()` is declared and never defined (`aspace.hpp:71`), and `unmap()` returns `NotSupported` (`aspace.cpp:61`). Is a phys module expected to need them?
2. `KernelPackageLoader::handoff_payload()` is declared, never defined (`kernel_package_loader.hpp:57`).
3. `make_acpi_table_set()` (`kernel/phys/acpi.cpp:19`), `acpi::find_debug_port()`, `ModuleLoader::descriptor()`, `BootObi::memory_config()` and `global_boot_options()` have no production caller that I found. Which phys feature are they waiting for?
4. `Handoff::uart` is read only by `kernel/tests/fake-kernel`; the kernel's logger hardcodes `0x3F8` (`logz4/kernel.cpp:26`). Is the kernel meant to take the port from the handoff? If so, `arch_uart_handoff()` should be decided too: it reports the UART as live even when `activate()` found it faulty (`serial_console.cpp:72-74`, `89-91`).
5. `multiboot::apply_memory_map()` is used only by its test, and its rule differs from the path that boots: it registers ACPI-reclaimable memory as usable and then reserves it, while `LegacyMemoryTranslator::to_obi_type()` folds it to `Reserved`. Which rule is wanted?
6. `Handoff::efi_system_table` and `ArchHandOff` are never filled (documented as future).
7. `_purecall` (`cpp_dependencies.cpp:9`) is the MSVC name. Is a Windows-ABI target planned?
8. `kernel/lib/lz4` has only test and fuzz users. Is it kept as an independent check on obi's decoder?

## Fair

Not touched by this area.
