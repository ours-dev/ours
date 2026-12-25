# gn-build-cleanup: converge GN build state, enforce layer boundaries, and streamline packaging and test contracts

**Date**: 2026-12-25
**Status**: Accepted

## Problem

A full audit of all 332 GN files (`.gn`, `.gni`, `BUILD.gn`) across the repository revealed four structural defects rooted in half-migrated Fuchsia/Zircon scaffolding layered underneath local workarounds:

1. **Fragmented and self-contradictory toolchain state**: Nine overlapping variables (`in_default_toolchain`, `ours_toolchain`, `runtime_environment`, `toolchain_environment`, `toolchain_base_environment`, `is_kernel`, `is_host_toolchain`, `current_cpu`, `ours_cpu`) describe compilation context and actively disagree. Most critically, `//build/toolchain/ours:kernel-$target_cpu` is set as `default_toolchain` (where GN ignores `toolchain_args`), while `host` and `host-*san` set `in_default_toolchain = false` and `ours_toolchain = false`, falling into the `else` branch of `//build/toolchain/toolchain_environment.gni` so **`toolchain_environment == "user"` on every host toolchain**. Ten files work around this with `!is_host_toolchain && toolchain_environment == "user"`, while `//system/service/init` relies on the bug and `//system/service/kv_vault` / `//benches/system/endpoint` are exposed to host crashes. Meanwhile, `tests/hermetic-smoke` compiles inside the half-configured default toolchain, and 25 unrelated library directories get loaded into the default toolchain because `//:default` depends on bare `:host_tests`.
2. **Inverted layer boundaries**:
   - `//build/config/BUILDCONFIG.gn` and `//build/config/BUILD.gn` reach upward into `//kernel/products:host-prelude`, `//system/public:public.config`, and `//system/lib/libc:headers.after`.
   - `//build/switch/kernel_switchset.gni` and `//build/toolchain/ours/BUILD.gn` smuggle 17 internal `//kernel/*` and `//system/*` header configs globally (with two drifted lists), and `phys_switchset.gni` applies both `//kernel/products:kernel.config` and `//kernel/phys:phys.config`, applying `:standalone`, `:warnings`, and `:abi` twice and leaking kernel macros (`SCHED_*`, `MM_*`, `-fpie`) into phys.
   - `//system/user_executable.gni` imports `//kernel/phys/kernel_elf_binary.gni` (used by 0 targets in `kernel/phys/`), and `//build/product/product.gni` imports `//kernel/kernel_image.gni` and `//kernel/kernel_package.gni`.
   - `//build/toolchain/ours/elf_link.py` unconditionally enforces kernel `.init.rodata` constraints on user and phys links.
   - `tools/ours/` hardcodes private GN subtarget names (`_obi.dev.rsp`, `bootfs_dist_generate`), x86 bootshim paths, and kernel ELF paths across 7+ scripts instead of reading generated build manifests.
3. **Active bugs and silent verification blind spots**:
   - `//kernel/products/image/dev/BUILD.gn:633` omits `${ours_variant_suffix}`, so the `kernel-ubsan` profile silently tests `rel` (`kernel.dev.obi`) without UBSan.
   - `//kernel/phys/BUILD.gn` leaves `phys_executable("physload")` unguarded at file scope, crashing in host/default toolchains, blocking `//kernel/phys:tests`, and forcing 8+ files to bypass `//kernel/mm:headers` / `//kernel/phys:headers`.
   - `//build/rust/rust_artifact.gni` excludes `testonly` and `visibility` without forwarding them, so `rust-toolchain-smoke-test` compiles with `testonly = false` and is never run by `./ours test` or `verify`.
   - `//system/lib/eftl:tests` (32 host tests) and 8 other test groups are orphaned from `//:host_tests`.
   - `//kernel/arch/{arm,riscv}/BUILD.gn` pass `public = [...]` instead of `headers = [...]` to `cpp_interface()`, resolving nonexistent paths.
   - `//build/toolchain/variant_toolchain_suite.gni:84` validates empty `_suite_tags` instead of `_toolchain_tags`; `phys_switchset.gni` omits `"kernel"` from `tags` and ignores `ours_strip_phys_binaries`; `copy_command.sh` is invoked without `--python-exe=python3`.
   - `//build/toolchain/ifs_shared_library.gni` references undefined `$clang_cpu` and sets `script = _llvm_ifs` in violation of `.gn`'s `script_executable = "python3"`; `//build/config/compiler/gcc.gni` unconditionally `read_file`s `gcc.cipd_version` even in Clang mode.
4. **Heavy redundancy and god files**:
   - Every OBI block (`kernel_package`, `user_bootfs`, and even empty `kernel_cmdline`) runs a 6-layer pipeline (5 GN targets, 3 intermediate files, 2 Python processes producing identical JSON before FINI) while writing empty depfiles that break incremental rebuilds for `resource()` inputs.
   - `products/bringup.gni` declares 8 policy fields of which 7 are ignored for predefined images and actively contradict `dev` / `dev.dbg_1`, while `product_info.json` writes `"dev"` instead of `"kernel.dev"`.
   - `BUILDCONFIG.gn` (288L), `build/config/BUILD.gn` (567L), `ours_toolchain.gni` (627L), `kernel/products/BUILD.gn` (214L), `kernel/products/image/dev/BUILD.gn` (745L with 538L inline `root.cm`), and root `BUILD.gn` (422L) each mix 5-8 distinct responsibilities.

## Goals and non-goals

### Goals
- **Single-source toolchain state machine**: Replace inferred/overlapping environment variables with one explicit `toolchain_environment` enum (`"default"`, `"host"`, `"user"`, `"kernel"`, `"kernel.phys"`), five mutually-exclusive boolean predicates, a dedicated compiler-less `//build/toolchain/ours:default` meta toolchain, and exported `host_toolchain` / `user_toolchain` / `phys_toolchain` labels.
- **Preserved and repaired future scaffolding**: Retain and fix Hermetic/IFS (`hermetic_source_set`, `ifs_shared_library`, `ifs_extract`, `tests/hermetic-smoke`), Rust (`build/rust/` and toolchain `rust_*` tools), and GCC/restat/LTO (`cxx_compiler = "gcc"`, `restat_cc`, `lto`/`thinlto`) so they are structurally clean, isolated, and actually verified rather than broken or leaking into default builds.
- **Unidirectional layer DAG**: Eliminate all `build/ -> kernel/`, `build/ -> system/` (where generic), and `system/ -> kernel/phys/` inversions; move shared ELF and OBI primitives to `build/elf/` and `build/obi/`; separate `kernel.config` and `phys.config` cleanly; split god files by single responsibility.
- **Slim, incremental packaging and truthful manifests**: Collapse the 6-layer OBI/dist pipeline to a single collision-checking FINI step with real depfiles; skip manifest generation for `kernel_cmdline()`; derive `product_info.json` and `host_tests.json` from GN metadata so `products/bringup.gni` carries no dead/contradictory fields and `tools/ours/` stops hardcoding private GN targets or x86 paths.
- **Uniform test and target contracts**: Establish one `group("tests")` convention, guard target-only binaries so `:headers` targets are safe in every toolchain, eliminate duplicate/orphaned test suites, and remove confirmed dead files/configs/toolchains/stubs.

### Non-goals
- Changing runtime kernel, phys, or userspace C++ behavior (except where a previously skipped sanitizer/UBSan or test now executes as intended).
- Replacing GN or Ninja, or removing the `ninja -C <out> verify` workflow introduced by `.agents/tasks/gn-verify/DESIGN.md`.
- Adding production Rust crates or enabling GCC CI runs today (only keeping their GN infrastructure sound and clean).
- Eliminating all kernel `prefix_configs` in one jump where kernel headers still have deep transitive includes (centralize them cleanly behind `//kernel/products:kernel.headers` first, then pare down incrementally).

## Design

### Target Architecture (Unidirectional 4-Layer DAG)

```text
Layer 0  build/{config,toolchain,elf,obi,cpp,rust,testing}
           Pure generic build primitives, toolchains, ELF/OBI/Rust/Hermetic rules.
           Zero references to //kernel/* or //system/*.

Layer 1a system/public & system/
           Cross-environment public headers & prelude contract (//system/public),
           userspace compile/link configs (//system:user.*), user_executable(),
           component_manifest(), userspace libs/services/drivers.

Layer 1b kernel/
           Kernel & phys compile/link configs (//kernel/products, //kernel/phys),
           kernel_executable(), phys_executable(), kernel images (dev, dev.dbg_1).
           May depend on Layer 0 and Layer 1a; never depended on by Layer 0.

Layer 2  products/
           Product selection (products/bringup.gni -> //products/bringup).
           Aggregates chosen kernel_image() targets and emits metadata-derived
           product_info.json (real .obi, .debug.json, bootshim, switchset paths).

Layer 3  tools/ours/ & build/verify/
           Build/test/QEMU/coverage orchestration. Consumes generated JSON
           manifests (product_info.json, host_tests.json, fuzzers.json,
           *.debug.json) only -- no private GN subtargets or hardcoded x86 paths.
```

### Mechanism 1: Toolchain Identity State Machine (Wave 1)

1. **Dedicated meta default toolchain**:
   - Define `basic_toolchain("default")` in `//build/toolchain/ours/BUILD.gn` containing only `"stamp"` and `"copy"` tools (no `cc`, `cxx`, `asm`, `link`, `rust_*`).
   - `BUILDCONFIG.gn` calls `set_default_toolchain("//build/toolchain/ours:default")` and removes `target_toolchain = "//build/toolchain/ours:kernel-$target_cpu"`.
   - Any accidental compiled target evaluated in `default_toolchain` fails at `gn gen` time.
   - Root `//BUILD.gn` switches `//:default` from bare `:host_tests` to `:host_tests($host_toolchain)` (while keeping a default-toolchain redirect `group("host_tests") { public_deps = [ ":host_tests($host_toolchain)" ] }` so `ninja host_tests` continues to work without loading 25 library `BUILD.gn` files into `default_toolchain`).
   - `//tests/hermetic-smoke:{extract_ifs,hermetic}` moves to `($user_toolchain)`, a genuine ELF toolchain with `ld.lld` and `solink`, instead of compiling in the half-configured default toolchain.

2. **Single explicit `toolchain_environment` enum**:
   - Declared directly in `BUILDCONFIG.gn` via `declare_args()`:
     ```gn
     toolchain_environment = "default"
     ```
   - Every `ours_toolchain()` invocation validates `invoker.environment` is in `["host", "user", "kernel", "kernel.phys"]` and sets `toolchain_environment = invoker.environment` in `toolchain_args`. Because GN ignores `toolchain_args` on the default toolchain, `default` automatically retains `"default"`.
   - Five strictly mutually-exclusive boolean predicates derived in `BUILDCONFIG.gn`:

     | Context | `toolchain_environment` | `in_default_toolchain` | `is_host_toolchain` | `is_user_toolchain` | `is_kernel` | `is_phys` |
     |---|---|---|---|---|---|---|
     | `//build/toolchain/ours:default` | `"default"` | `true` | `false` | `false` | `false` | `false` |
     | `//build/toolchain/ours:host*` | `"host"` | `false` | `true` | `false` | `false` | `false` |
     | `//build/toolchain/ours:user-$cpu` | `"user"` | `false` | `false` | `true` | `false` | `false` |
     | `//build/switch/set/dbg.*:kernel_*` | `"kernel"` | `false` | `false` | `false` | `true` | `false` |
     | `//build/switch/set/phys.*:kernel.phys_*` | `"kernel.phys"` | `false` | `false` | `false` | `false` | `true` |

   - `is_freestanding_kernel = is_kernel || is_phys` serves shared freestanding defaults until Wave 3 moves environment policies out of `BUILDCONFIG.gn`.
   - Remove dead state variables: `runtime_environment`, `toolchain_tools`, `kernel_assert_level`, `target_platform`, `current_platform`, `toolchain_base_environment`, and `in_default_toolchain` as a `declare_args` override.
   - Export canonical toolchain labels from `BUILDCONFIG.gn`:
     - `host_toolchain` (still rebounds to `host-{asan,tsan,lsan,tysan}` inside sanitizer toolchains)
     - `user_toolchain = "//build/toolchain/ours:user-$target_cpu"`
     - `phys_toolchain = "//build/switch/set/phys.dbg_0:kernel.phys_${target_cpu}.phys.dbg_0"`
   - Simplify all 10 `!is_host_toolchain && toolchain_environment == "user"` workarounds to `is_user_toolchain`; fix `//system/service/init/BUILD.gn` so `:autorun` and `:directory_uses` remain host-accessible without relying on the `"user"` bug; guard `//kernel/phys/BUILD.gn` phys-only binaries with `if (is_phys)` and `//kernel/arch/x86/kernel/BUILD.gn` code-patch alternatives with `if (is_kernel)`.

3. **Core toolchain & image bug fixes bundled in Wave 1**:
   - `//kernel/products/image/dev/BUILD.gn:633`: apply `${ours_variant_suffix}` to `vmours` so `kernel-ubsan` actually instruments `rel` (`kernel.dev.obi`).
   - `//build/toolchain/variant_toolchain_suite.gni:84`: validate `_toolchain_tags` instead of empty `_suite_tags`; skip `host = true` selectors in non-host suites.
   - `//build/switch/phys_switchset.gni`: add `"kernel"` to `tags` and `exclude_variant_tags = [ "instrumentation-runtime" ]`, wire `strip = ours_strip_phys_binaries`, fix stale assert/comment.
   - `//build/toolchain/default_tools.gni:21`: pass `--python-exe=python3` to `copy_command.sh`.
   - `//kernel/phys/kernel_elf_image.gni:147`: check `_debug_suffix != ""` instead of dereferencing `ours_toolchain.link_output_suffix` unguarded.
   - `//kernel/arch/{arm,riscv}/BUILD.gn`: fix `public = [...]` -> `headers = [...]` in `cpp_interface("headers")`.
   - Wire `//kernel/phys:tests` into `//:host_tests` once `//kernel/phys/BUILD.gn` is guarded.

### Mechanism 2: Dead Asset Cleanup & Scaffolding Repair (Wave 2)

- **Remove confirmed 0-caller dead assets**:
  - Dead files: `build/config/build_api_module.gni`, `build/toolchain/{concurrent_jobs,toolchain_action,variant}.gni`, `build/toolchain/verify_depfile.py`, `build/switch/BUILD.gn`, `build/config/ours/debug_level.gni`, `kernel/kernel_shell_script.gni`, `kernel/phys/shim_executable.gni`, `tests/random_id.cpp`.
  - Dead configs/pools/toolchains: 11 unused configs + `pool("local")` + empty `default_libs` in `build/config/BUILD.gn`; 5 dead `kernel-{x86,riscv,arm}` and `kernel-phys-{x86,arm}` toolchains in `build/toolchain/ours/BUILD.gn` (migrating `kernel/arch/riscv/phys:entry` to `phys.dbg_0:kernel.phys_riscv.phys.dbg_0` so `kernel-phys-riscv` can retire too); dead `code_patching_hermetic_stub` (`hermetic_stub.py`); dead `kernel:tests`/`boot_tests`, `kernel/lib:tests`, `kernel/platform:kernel-tests` broken rollups; 15+ empty `kernel-tests`/`phys-tests` stubs.
- **Repair preserved scaffolding (Hermetic/IFS, Rust, GCC/restat/LTO)**:
  - **Rust (`build/rust/`)**: fix `rust_artifact.gni` and all 6 `rust_*.gni` wrappers to explicitly forward `testonly` and `visibility`; wire `//build/rust:rust-smoke-unit` into `//:host_tests` so both binary and unit-test Rust paths actually execute under `./ours test`.
  - **Hermetic / IFS (`build/toolchain/{hermetic_source_set,ifs_shared_library,ifs_extract}.gni`)**: fix `$clang_cpu` -> `current_cpu` (via `standard_ours_targets` triple/arch mapping) and route `llvm-ifs` through `toolchain_utils_action()` (fixing `.gn:11` violation) in `ifs_shared_library.gni`; fix `"ouput_dir"` typo in `hermetic_source_set.gni`; remove unused imports; verify `tests/hermetic-smoke` builds cleanly in `$user_toolchain`.
  - **GCC (`build/config/compiler/gcc.gni`)**: guard `read_file("$_prebuilt_gcc_root/.versions/gcc.cipd_version", "json")` under `if (is_gcc)` so Clang builds never require a fake macOS `.versions/gcc.cipd_version` file; keep `gnu_linker_synthetic_symbols`, `restat_cc`, and `lto`/`thinlto` intact.

### Mechanism 3: Boundary Inversion Removal & God-File Split (Wave 3)

- Move `kernel_elf_binary.gni` and `kernel_elf_image.gni` from `kernel/phys/` into `build/elf/` (renamed/kept cleanly as `elf_binary.gni` / `elf_image.gni` or preserving `kernel_elf_*` names if clearer) and share their strip + `binaries`/`debug_symbol_files` metadata logic with `phys_executable.gni`.
- Move `//kernel/include/ours/prelude.hpp` config ownership to `//system/public:prelude` (the shared cross-environment public header contract), and let each toolchain (`host`, `user`, `kernel`, `phys`) pass its own domain configs rather than hardcoding `//kernel/products:*` or `//system/public:*` inside `BUILDCONFIG.gn` or `build/config/BUILD.gn`.
- Separate `//kernel/phys:phys.config` from `//kernel/products:kernel.config` (both share `//kernel/products:standalone`, `:warnings`, `:kernel_debug`, and `//kernel/arch/$ours_cpu:abi`, with zero double application and zero kernel-only `SCHED_*`/`MM_*`/`-fpie` macros in phys).
- Centralize kernel header smuggling behind one `//kernel/products:kernel.headers` config (eliminating 17 `//kernel/*` labels from `build/switch/kernel_switchset.gni`).
- Narrow `build/toolchain/ours/elf_link.py`'s `.init.rodata` invariant check behind an explicit `--check-init-rodata` flag enabled only for kernel toolchains.
- Collapse circular `ours_toolchain_suite.gni -> variant_toolchain_suite.gni -> ours_toolchain.gni` into a single `ours_toolchain_suite.gni`; extract Rust tool definitions in `ours_toolchain.gni` into `build/toolchain/ours/rust_tools.gni`; prune 7 unused tool-override knobs and 8 unread `toolchain_variant` fields.
- Split `build/config/BUILD.gn` (567L) into focused files (`compiler`, `link`, `mac`, `pools`) and move `hermetic-code-blob` configs + linker script into `kernel/lib/code_patching/`.
- Eliminate `build/product/product.gni -> //kernel/{kernel_image,kernel_package}.gni` inversion by placing OBI image/package/bootfs wrappers alongside `kernel_cmdline.gni` in `build/obi/`.

### Mechanism 4: Slim OBI Packaging & Metadata-Driven `product_info.json` (Wave 4)

- Collapse `build/dist/` + `build/obi/`'s 6-layer pipeline into a single manifest expansion + conflict-check + `.fini` generation step that emits a real depfile listing every source file; skip manifest generation entirely for `kernel_cmdline()` (`type = "cmdline"`). Remove unused `dist/` wrappers (`distribution_entries_file`, `distribution_entries_from_fini`, `distribution_manifest_copy`, `generated_resource`, `distribution_schema.json`) and broken/0-caller `resource_group` / `resource_tree` / `zbi_input_barrier`.
- Add depfile generation to `build/obi/pack_action.py` (recording `@rsp` and every `.fini` source file) so static `resource()` edits trigger incremental `.obi` rebuilds.
- Extract the 538-line inline `component_manifest("root.cm")` out of `kernel/products/image/dev/BUILD.gn` into a dedicated `kernel/products/image/dev/root_manifest.gni` (or `BUILD.gn`), and factor shared image scaffolding (`cmdline` common args, `physload`/`physboot` deps) between `dev` and `dev.dbg_1`.
- Remove unused/contradictory policy fields from `products/bringup.gni` and make `product()` build `product_info.json` by walking real GN metadata (`obi_images`, `binaries`) emitted by `kernel_image()` and `bootshim`, producing exact relative paths for `.obi`, `.debug.json`, and bootshim without `"kernel."` prefix hacks.

### Mechanism 5: Uniform Test Contracts, Orphan Triage & Boilerplate Reduction (Wave 5)

- Standardize one `group("tests")` rule repo-wide: every library `group("tests")` lives in the directory and redirects its host test executables via `($host_toolchain)`, while host `executable` targets are guarded under `if (is_host_toolchain)` so `:headers` never instantiates ~90+ test binaries in kernel/user toolchains.
- Emit `$root_build_dir/host_tests.json` via `generated_file` metadata (parallel to `fuzzers.json`), eliminating `NOT_TESTS = ("//benches/",)` and triple `gn` subprocess calls.
- Triage and wire orphaned suites (`//system/lib/eftl:tests` 32 tests, `metrics:tests`, `metricsd:tests`, `derive:tests`, `hsien:tests`, `logz4:tests`); remove duplicate `//system/lib/protocols:tests`; pin `//system/lib/counters:ids.gen` and `gen_published_offsets_test` to `$default_toolchain`; move non-testonly CLI `prof-fold` out of `//:host_tests` into `//:default`.
- Streamline `kernel/tests/BUILD.gn` (default common deps inside `kernel_test()` + single test list), `benches/kernel/**`, `system/`'s 5 duplicated header-gen rules, `googletest/BUILD.gn` (`testonly = true`, `public_deps = [ ":gtest" ]`), and remove ~140 redundant `import()` lines (`cpp_interface.gni`, `toolchain_environment.gni`, `clang.gni`).

### Mechanism 6: Clean `build/verify/` and `tools/ours/` Contract Boundary (Wave 6)

- Migrate `tools/ours/` (`configure.py`, `ci.py`, `emu/qemu.py`, `emu/vmware.py`, `emu/debug.py`, `test/selection.py`, `coverage/kernel.py`, `perf/step_count.py`) and `build/verify/run.py` to consume `product_info.json`, `host_tests.json`, `fuzzers.json`, and `*.debug.json` exclusively — removing hardcoded `_obi.dev.rsp`, `bootfs_dist_generate`, `kernel.dev*.obi`, x86 bootshim, and `vmours.with-tests` paths.
- Consolidate duplicated host-test runner logic between `tools/ours/test/host.py` and `build/verify/run.py` into one shared Python module; decouple `boot_default` in `build/verify/BUILD.gn` from forcing all 4 sanitizer host builds when only `boot_default` is requested; auto-track `tools/ours/` Python inputs via depfile in `verify_boot`.

## Alternatives considered

1. **Keep `kernel-$target_cpu` as `default_toolchain` and only patch `toolchain_environment.gni` for `host`**:
   - *Rejected*: Leaves the default toolchain with real cross-compiler tools (`cc`/`cxx`/`link`) paired with non-kernel, non-host `BUILDCONFIG.gn` defaults. Any target accidentally evaluated without a toolchain suffix (like `tests/hermetic-smoke` today) silently builds with broken flags instead of failing fast. Using `basic_toolchain("default")` structurally makes invalid default-toolchain compilation impossible.
2. **Delete Hermetic/IFS, Rust, and GCC/restat scaffolding altogether**:
   - *Rejected by user (2026-12-25)*: All three are intentional investments for upcoming work. Instead of deleting them, Wave 2 repairs their real bugs (`testonly` forwarding, `$clang_cpu`, `script = _llvm_ifs`, unconditional `gcc.cipd_version` read) and isolates them cleanly.
3. **Replace `build/verify/` Ninja verification steps entirely with Python CLI orchestration**:
   - *Rejected*: `.agents/tasks/gn-verify/DESIGN.md` intentionally made `ninja -C <out> verify` / `verify_full` / `coverage` first-class build steps with pool serialization and Ninja incremental stamps. Wave 6 preserves that contract while unifying the underlying host-test runner and removing hardcoded paths and stale input lists.
4. **Eliminate all `prefix_configs` from kernel toolchains immediately**:
   - *Rejected*: Core kernel headers (`thread.hpp`, `spin_lock.hpp`, `page_table.hpp`) transitively include `gktl`, `ffl`, `lockdep`, `concurrent`, `ktl`, `mtl`, `logz4`. Removing `prefix_configs` outright requires auditing/editing hundreds of kernel `BUILD.gn` files simultaneously. Centralizing them into one `//kernel/products:kernel.headers` config first removes the `build/ -> kernel/` boundary violation safely, enabling gradual per-module dep cleanup later.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Hermetic/IFS (S1), Rust (S2), GCC/restat/LTO (S3) scaffolding | A: Delete unused scaffolding / B: Retain and fix bugs + isolate cleanly | B (once confirmed intentional) | Retain for upcoming work | B — 2026-12-25 |
| `kernel/products/image/fake` (S4) in `//:default` | A: Remove obsolete `fake` image from `//:default` / B: Keep `fake` but drop unused `common_package_items` (`userboot`/`vdso`) and fix stale comment | A (once `vmours` boots every commit) or B if fast phys-only smoke desired | Open (defer to Wave 2/4) | B — 2026-12-25 |
| `product.gni` inline-image branch & `resource.gni` (S5) | A: Keep minimal `resource()` (fix depfiles, delete buggy `resource_group`/`resource_tree`) and drop unused inline-image branch in `product.gni` / B: Keep both smoke-tested | A | Open (defer to Wave 4) | A — 2026-12-25 |
| `kernel/products/image/dev` under `select_variant` | A: Apply `${ours_variant_suffix}` to `dev` (same as `dev.dbg_1`, fixing `kernel-ubsan` on `rel`) / B: Only apply for non-coverage variants | A (verify `coverage-kernel` compiles on `vmours` too) | Open (confirm in Wave 1) | A — 2026-12-25 (verified `ubsan-trap` build+boot & `coverage-kernel` `gn gen`) |

## Testing and verification

Each wave lands as its own commit and is verified before moving to the next:
- **Wave 1**:
  1. `gn gen` on default `bringup.x86` succeeds with `basic_toolchain("default")` (proving zero compiled targets leak into `default_toolchain`).
  2. `gn desc` check confirming `toolchain_environment` equals `"default"`, `"host"`, `"user"`, `"kernel"`, `"kernel.phys"` in each respective toolchain and `//build/toolchain/ours:host` no longer reads `"user"`.
  3. `./ours build` + `./ours test` (host tests including newly unlocked `//kernel/phys:tests` + both QEMU `dbg` and `rel` boots).
  4. Configure & build `kernel-ubsan` (`select_variant=["ubsan-trap"]`) and confirm via `gn desc` that BOTH `dev` and `dev.dbg_1` resolve `dbg.0-ubsan-trap` / `dbg.1-ubsan-trap`, and boot both.
  5. Verify `tests/hermetic-smoke` builds cleanly in `$user_toolchain`.
- **Wave 2**:
  - `./ours build` + `./ours test` confirming `rust-toolchain-smoke-test` AND `rust-smoke-unit` both show `testonly = true` in `gn desc` and actually execute in `host-tests.log`; confirm `gn gen` succeeds without `prebuilt/gcc/.../.versions/gcc.cipd_version`; confirm `ifs_shared_library` smoke check passes.
- **Wave 3–6**:
  - Per-wave `gn gen` + `./ours build` + `./ours test --profile verify` + `gn check` / `tools/ours` unit tests (`pytest` / `unittest`), plus explicit incremental-rebuild test for `resource()` / `.obi` in Wave 4 and `eftl` 32 tests execution in Wave 5.

## Open questions

- Whether `kernel/products/image/fake` (S4) should be removed from `//:default` or kept as a stripped-down phys-only smoke image without `userboot`/`vdso` (decided before Wave 2/4).
- Whether `build/switch/set/phys.dbg_0` should keep `debug_level = 2` (and be renamed or documented accurately) or match `dbg.0` (`debug_level = 0`), since phys currently runs with `KERNEL_DEBUG_LEVEL=2` assertions enabled.
- Whether `kernel/products/image/dev` under `select_variant = ["coverage-kernel"]` compiles and boots cleanly with `//system/lib/profdata:runtime` (will be verified directly during Wave 1).
