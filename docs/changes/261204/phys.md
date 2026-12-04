# phys changes

## Wire boot-time kernel code patching in physboot and package alternative blobs (2026-12-04)

**Files**
- `kernel/arch/x86/lib/arch/include/arch/x86/processor/feature.hpp` — add `Erms` (`CPUID.7:EBX[9]`) and `Fsrm` (`CPUID.7:EDX[4]`) to `arch::CpuFeatureType`
- `kernel/arch/x86/lib/arch/include/arch/x86/code_patches.hpp` — define canonical x86 code-patch case IDs shared between assembly patch sites and `physboot`
- `kernel/arch/x86/BUILD.gn` — export `arch/x86/code_patches.hpp` in `//kernel/arch/x86:headers`
- `kernel/lib/code_patching/include/lib/code_patching/code_patching.hpp` — import `ours::VirtAddr`, define `PackedCodePatchHeader`, and add `load_bias` to `apply_code_patches()`
- `kernel/lib/code_patching/code_patching.cc` — apply `load_bias` when computing target patch addresses
- `kernel/lib/code_patching/code_patching.gni` — forward `case_id`/`case_num` metadata and add `code_patch_alternatives` GN template
- `kernel/lib/code_patching/generate_case_sizes.py` — honour explicit `case_num` and guard `.set CASE_ID_*` with `.ifndef`
- `kernel/lib/code_patching/pack_alternatives.py` — pack hermetic alternative `.bin` blobs into 8-byte-aligned `PackedCodePatchHeader` records
- `kernel/phys/kernel_elf_image.gni` — package `<image>/code-patch-alternatives` alongside `<image>/code-patches` when `has_patches` is set
- `kernel/phys/include/ours/phys/kernel_package.hpp` — add `CODE_PATCH_ALTERNATIVES` BootFS filename constant
- `kernel/phys/include/ours/phys/kernel_package_loader.hpp` — expose `code_patches()` and `code_patch_alternatives()` spans
- `kernel/phys/kernel_package_loader.cpp` — resolve optional `<kernel_dir>/code-patches` and `<kernel_dir>/code-patch-alternatives` payloads
- `kernel/phys/include/ours/phys/elf_image.hpp` — expose `image_base()` for computing patch-site physical offsets
- `kernel/phys/include/ours/phys/code_patching.hpp` — declare `arch_apply_kernel_code_patches()`
- `kernel/arch/x86/phys/code_patching.cpp` — select x86 ERMS alternatives via `X86CpuFeature` and apply patches before RX mappings are installed
- `kernel/phys/physboot.cpp` — validate and apply `<kernel_dir>/code-patches` to the loaded kernel image before `build_kernel_aspace()`
- `kernel/phys/BUILD.gn` — link `//kernel/lib/code_patching` and `//kernel/arch/x86/phys/code_patching.cpp` into `physboot`

**Symptom**
`physboot_init()` carried a `TODO` instead of applying `<kernel_name>/code-patches`, hermetic alternative `.bin` payloads were not packaged into the kernel BootFS, and `code_patching.hpp` failed to compile in `phys` because `VirtAddr` was unqualified inside `namespace code_patching` and `CodePatchEntry::patch_site` held link-time offsets rather than `physboot`'s physical placement address.

**Cause**
`//kernel/lib/code_patching` and `vmours/code-patches` extraction had been scaffolded independently of `physboot`'s final three-stage OBI/BootFS loader. Without packaging hermetic alternative blobs into BootFS, translating link-time `patch_site` offsets by `placement.base - image.image_base()`, and hooking `physboot_init()` before `build_kernel_aspace()` seals `.text` read-only, any `.code_patch_start` or `.code_patching.blob` site in `vmours` went unpatched at boot.

**Change**
Packaged reachable `code_patching_hermetic_alternatives` into `<image>/code-patch-alternatives` using 16-byte `PackedCodePatchHeader` headers, resolved both `<kernel_dir>/code-patches` and `<kernel_dir>/code-patch-alternatives` in `KernelPackageLoader`, added `load_bias` to `code_patching::apply_code_patches()`, and wired `apply_kernel_code_patches()` into `physboot_init()` immediately after `image.relocate()` and before `build_kernel_aspace()`:

```cpp
// kernel/phys/physboot.cpp
auto const load_bias = std::to_underlying(placement_base) - image_base;
ustl::views::Span<code_patching::CodePatchBlob const> const blob_span{blobs.data(),
                                                                      blobs.size()};
auto const applied = arch_apply_kernel_code_patches(entries, blob_span, load_bias);
log::info("physboot: applied {} of {} code patch(es)", applied, entries.size());
```

Because patching runs on `phys`'s writable identity mapping of `[placement.base, placement.base + image.size())` before `build_kernel_aspace()` installs read-only executable kernel PTEs and before any CPU fetches an instruction from `vmours`, W^X is preserved without toggling `CR0.WP`.

**Reference**
Zircon `zircon/kernel/phys/boot-zbi.cc` (`BootZbi::Load()` code-patching step before handoff) and `zircon/kernel/arch/x86/code-patches/code-patches.cc` (`ArchPatchCode()`).

**Verification**
- `python3 scripts/format_cpp.py --check`, `python3 scripts/format_gn.py --check`, `prebuilt/clang/llvm-23/bin/clang-tidy -p out/mm-oop-review --header-filter='^$'`, and `python3 scripts/lint_docs.py --changed`: 0 diagnostics.
- `python3 .agents/skills/verify/scripts/boot_check.py --out out/mm-oop-review --no-build`:
  - `dbg PASS (5.7s, 46 passed, 5 skipped, 0 failed, 0 error lines)`
  - `rel PASS (5.0s, 44 passed, 8 skipped, 0 failed, 7/7 required, 0 error lines)`
  - `host-tests PASS (186 passed, 0 failed, 4.8s)`

**Deliberately not done**
Did not add dynamic BootFS directory scanning for loose alternative files; packing alternatives into one `<image>/code-patch-alternatives` file keeps `KernelPackage` as the single owner of `<kernel_dir>/` filenames and parses zero-copy into a fixed `StaticVec`.

**How it was found**
Inspecting `kernel/phys/physboot.cpp:203` while planning boot-patched x86 `memcpy` and `memset` overrides revealed that `apply_code_patches()` had no caller in the boot chain.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must `physboot` add `placement.base - image.image_base()` rather than `load_base - image.image_base()` when patching `vmours` before `build_kernel_aspace()`?
2. Why are canonical `CASE_ID_*` numbers defined in `arch/x86/code_patches.hpp` instead of relying on an auto-numbered header generated inside `vmours`'s GN graph?
3. Why does patching before `build_kernel_aspace()` avoid needing `CR0.WP` toggles on x86?
