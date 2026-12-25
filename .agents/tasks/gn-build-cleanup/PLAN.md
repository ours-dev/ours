# gn-build-cleanup: phased execution plan across 6 waves

**Date**: 2026-12-25
**Status**: Accepted

## Request

Perform a full-scale architectural cleanup of the GN build system: eliminate redundancy, converge fragmented state, clarify and enforce layer boundaries, and make each build file concrete with single responsibility. Keep and repair planned future scaffolding (Hermetic/IFS, Rust, GCC/restat/LTO) while optimizing overall build architecture.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Keep S1 (Hermetic/IFS), S2 (Rust), S3 (GCC/restat/LTO) | Delete vs Retain & fix | Retain & fix | Retain for upcoming work | Retain & fix — 2026-12-25 |
| Execution granularity | Big-bang vs 6 independent verifiable waves | 6 waves, one user confirmation per wave | Single-step Talking Loop | Approved Wave 1 — 2026-12-25 |

## Steps

1. **Wave 1 — Converge toolchain identity state machine & fix high-impact toolchain/guard bugs**
   - *What*:
     - Replace `kernel-$target_cpu` as `default_toolchain` with a compiler-less `basic_toolchain("default")`; switch `//:default` to depend on `:host_tests($host_toolchain)` and `//tests/hermetic-smoke:{extract_ifs,hermetic}($user_toolchain)`.
     - Make `toolchain_environment` an explicit `declare_args()` enum (`"default"`, `"host"`, `"user"`, `"kernel"`, `"kernel.phys"`) set directly by `ours_toolchain()` in `toolchain_args`; derive 5 mutually-exclusive predicates (`in_default_toolchain`, `is_host_toolchain`, `is_user_toolchain`, `is_kernel`, `is_phys`) plus `is_freestanding_kernel`; export `user_toolchain` and `phys_toolchain`; delete dead `runtime_environment`, `toolchain_tools`, `kernel_assert_level`, `target_platform`, `current_platform`, `toolchain_base_environment`.
     - Replace all `!is_host_toolchain && toolchain_environment == "user"` workarounds with `is_user_toolchain`; fix `//system/service/init/BUILD.gn` so host tests reach `:autorun`/`:directory_uses` cleanly.
     - Guard phys-only targets in `//kernel/phys/BUILD.gn` (`if (is_phys)`), `//kernel/arch/x86/phys/bootshim/BUILD.gn`, and code-patch alternatives in `//kernel/arch/x86/kernel/BUILD.gn` (`if (is_kernel)`); fix `kernel_elf_image.gni:147`; wire `//kernel/phys:tests` into `//:host_tests`.
     - Fix `dev/BUILD.gn:633` missing `${ours_variant_suffix}`, `variant_toolchain_suite.gni:84` tag validation + `host` selector filtering, `phys_switchset.gni` `"kernel"` tag & `ours_strip_phys_binaries`, `kernel/arch/{arm,riscv}/BUILD.gn` `headers = [...]`, and `default_tools.gni:21` `--python-exe=python3`.
   - *Why now*: Every downstream boundary and test cleanup depends on trustworthy toolchain identity and non-crashing `:headers` evaluation.
   - *Failing checks specifying the contract first*:
     - `gn desc` shows `//build/toolchain/ours:host` has `toolchain_environment == "user"` (failing before fix);
     - `gn ls` shows 26 directories instantiating compiled targets in `default_toolchain` (must drop to 0);
     - `//kernel/phys:tests` fails `gn gen` under host toolchain (must pass and run);
     - `select_variant=["ubsan-trap"]` leaves `dev` referencing `dbg.0` without `-ubsan-trap` (must resolve `dbg.0-ubsan-trap`).
   - *Verification*: `gn gen`, `gn desc` invariants, `./ours build`, `./ours test` (host tests including `boot-obi-test` and `build-id-note-smoke` + both QEMU boots), and `ubsan-trap` build/check.
   - *Commit*: `build(gn): converge toolchain identity state machine and fix core guards`.

2. **Wave 2 — Clean confirmed dead assets & repair retained scaffolding (Hermetic/IFS, Rust, GCC)**
   - *What*: Delete the 9 dead `build/` files, 2 dead `kernel/` `.gni` files, 11 dead configs + `pool("local")` + empty `default_libs`, 5 dead raw `kernel-*`/`kernel-phys-*` toolchains (moving `riscv/phys:entry` to `phys.dbg_0`), broken `kernel`/`kernel/lib`/`kernel/platform` rollups, 15+ empty test stubs, and `tests/random_id.cpp`. Fix `rust_artifact.gni` + 6 `rust_*.gni` `testonly`/`visibility` forwarding and wire `rust-smoke-unit`; fix `ifs_shared_library.gni` (`$clang_cpu` + `toolchain_utils_action`) and `hermetic_source_set.gni` typo; guard `gcc.gni` `.cipd_version` `read_file` under `if (is_gcc)`.
   - *Why now*: Removes noise before splitting files and moving boundaries, and makes all retained scaffolding genuinely green.
   - *Failing checks first*: `gn desc ... //build/rust:rust-toolchain-smoke-test testonly` is `false` (must become `true` and execute); `ifs_shared_library` smoke target fails on `$clang_cpu` (must pass); removing fake `gcc.cipd_version` breaks Clang `gn gen` (must succeed).
   - *Verification*: `./ours build`, `./ours test`, Rust smoke execution verified in `host-tests.log`, `ifs_shared_library` smoke verified.
   - *Commit*: `build(gn): remove dead build targets and repair rust, hermetic, and gcc scaffolding`.

3. **Wave 3 — Eliminate layer inversions & split core god files**
   - *What*: Move `kernel_elf_binary.gni`/`kernel_elf_image.gni` to `//build/elf/` and deduplicate `phys_executable.gni`; move `prelude` config ownership to `//system/public` and remove `//kernel/*` & `//system/*` hardcoding from `BUILDCONFIG.gn` and `build/config/BUILD.gn`; decouple `phys.config` from `kernel.config` (no duplicate flags or leaked kernel macros); centralize kernel `prefix_configs` behind `//kernel/products:kernel.headers`; gate `elf_link.py`'s `.init.rodata` check on `--check-init-rodata`; merge `variant_toolchain_suite.gni` into `ours_toolchain_suite.gni`; split Rust tools out of `ours_toolchain.gni` and prune unused overrides/`toolchain_variant` fields; split `build/config/BUILD.gn` by domain and move `hermetic-code-blob` to `kernel/lib/code_patching/`; move OBI package/image wrappers to `build/obi/` to remove `product.gni -> //kernel/` inversion.
   - *Why now*: With state clean and dead code gone, layer boundaries can be made strictly unidirectional.
   - *Verification*: Static grep confirms zero `//kernel/` imports or labels in `build/config/`, `build/toolchain/`, `build/product/`, `build/obi/`, `build/elf/`; `./ours build` + `./ours test --profile verify`.
   - *Commit*: `build(gn): enforce unidirectional layer boundaries and split core config/toolchain files`.

4. **Wave 4 — Collapse OBI/dist packaging pipeline & rebuild metadata-driven `product_info.json`**
   - *What*: Collapse 2-step JSON->JSON->FINI into 1 collision-checked FINI step with real depfiles; skip manifest pipeline for `kernel_cmdline()`; add depfile generation to `pack_action.py`; delete dead `build/dist/` templates/metadata and buggy `resource_group`/`resource_tree`; remove fake/contradictory policy fields from `products/bringup.gni` and generate `product_info.json` from real image/bootshim metadata; extract 538-line `root.cm` from `kernel/products/image/dev/BUILD.gn` and factor shared `dev`/`dev.dbg_1` recipe.
   - *Why now*: Establishes truthful machine-readable build manifests needed by Wave 6.
   - *Verification*: Touch a `resource()` input file and confirm Ninja rebuilds `.obi`; verify `product_info.json` lists real `kernel.dev.obi`, `kernel.dev.dbg_1.obi`, `.debug.json`, and bootshim paths; `./ours build` + `./ours test`.
   - *Commit*: `build(obi): collapse manifest pipeline, fix incremental depfiles, and derive product_info from metadata`.

5. **Wave 5 — Standardize test contracts, triage orphaned suites & remove boilerplate**
   - *What*: Enforce uniform `group("tests")` + `if (is_host_toolchain)` guards across `kernel/` and `system/`; emit `host_tests.json` metadata manifest; wire/triage `eftl:tests` (32 tests) and 8 other orphaned suites; remove duplicate `protocols:tests`; pin `counters:ids.gen` and `gen_published_offsets_test` to `$default_toolchain`; move `prof-fold` CLI out of `//:host_tests`; tighten `kernel/tests/BUILD.gn`, `benches/kernel/**`, `system/` header-gen boilerplate, `googletest/BUILD.gn`, and ~140 redundant `import()` lines.
   - *Why now*: Clean manifests + consistent toolchain guards make test registration automatic and uniform.
   - *Verification*: `./ours build` + `./ours test --profile verify`, verifying newly wired host tests pass under plain + ASan/TSan/LSan.
   - *Commit*: `build(test): standardize test registration, emit host_tests manifest, and wire orphaned suites`.

6. **Wave 6 — Clean `build/verify/` and `tools/ours/` manifest contracts**
   - *What*: Update `tools/ours/` and `build/verify/run.py` to read `product_info.json`, `host_tests.json`, `fuzzers.json`, and `*.debug.json` (removing `_obi.dev.rsp`, `bootfs_dist_generate`, hardcoded x86 bootshim, and ELF path strings); unify duplicate host-test runners; fix `verify_boot` Python dep tracking and sanitizer over-coupling; clean up `configure.py` Ninja target hint (`//products/...` -> `products/...`).
   - *Why now*: Completes the Layer 3 boundary once Layer 2 manifests exist.
   - *Verification*: `tools/ours` Python unit tests + `./ours test --profile verify` + `./ours check docs`.
   - *Commit*: `tools(ours): drive tooling and verify from generated GN manifests`.

## Files

Detailed per-wave file lists are scoped to each wave before execution. Primary files for **Wave 1**:
- Changed: `build/config/BUILDCONFIG.gn`, `build/config/BUILD.gn`, `build/toolchain/basic_toolchain.gni`, `build/toolchain/default_tools.gni`, `build/toolchain/toolchain_environment.gni`, `build/toolchain/variant_toolchain_suite.gni`, `build/toolchain/ours/BUILD.gn`, `build/toolchain/ours/ours_toolchain.gni`, `build/switch/phys_switchset.gni`, `BUILD.gn`, `kernel/phys/BUILD.gn`, `kernel/phys/kernel_elf_image.gni`, `kernel/arch/x86/kernel/BUILD.gn`, `kernel/arch/x86/phys/bootshim/BUILD.gn`, `kernel/arch/arm/BUILD.gn`, `kernel/arch/riscv/BUILD.gn`, `kernel/products/image/dev/BUILD.gn`, `kernel/products/image/dev.dbg_1/BUILD.gn`, `kernel/products/image/fake/BUILD.gn`, `kernel/products/image/BUILD.gn`, `system/service/{init,acpi-route,device-registry,counters,kv_vault}/BUILD.gn`, `system/lib/{launch,ort,ort/test,component/test/fixtures,testing/contract,fsio,counters,protocols}/BUILD.gn`, `benches/BUILD.gn`, `examples/BUILD.gn`, `tests/hermetic-smoke/BUILD.gn`.

## Test plan

- **Per-wave baseline**:
  - `./ours configure bringup.x86` -> `gn gen` exits 0 with zero warnings.
  - `./ours build` -> compiles clean (`0` errors).
  - `./ours test` -> all host tests pass (count strictly increases as `kernel/phys:tests`, Rust smoke tests, and `eftl:tests` come online) and both QEMU images (`kernel.dev.dbg_1.obi` and `kernel.dev.obi`) pass boot + `ktest`.
- **Wave 1 specific**:
  - `prebuilt/gn/gn ls out/bringup.x86 "//*(//build/toolchain/ours:default)" --type=executable` (and `source_set` with sources / `shared_library`) returns empty.
  - `prebuilt/gn/gn desc out/bringup.x86 //build/toolchain/ours:host` context verifies `toolchain_environment == "host"`.
  - `./ours configure bringup.x86 --out out/ubsan-check --variant ubsan-trap` confirms `//kernel/products/image/dev:ours` depends on `kernel_x86.dbg.0-ubsan-trap` and boots cleanly.
- **Full gate (Wave 3 & Wave 6)**:
  - `ninja -C out/bringup.x86 verify` passes plain + ASan/TSan/LSan host tests + `default`, `up`, `low-mem`, `kernel-ubsan` QEMU boots.
  - `./ours check docs` passes with zero errors.
