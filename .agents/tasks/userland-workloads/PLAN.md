# userland-workloads: step-by-step implementation plan for practical CLI utilities

**Date**: 2026-12-29
**Status**: Implemented

## Request

Add practical userspace I/O-intensive (`dd`, `cp`, `grep`) and compute-intensive (`sha256sum`,
`lz4`, `sort`) CLI programs to `ours` (`kernel.dev` `/boot/bin/`) to drive realistic workloads for
`./ours monitor` while growing the userland software ecosystem, along with shell background job
control (`&`, `jobs`, `wait`) for concurrent mixed-workload runs. No kernel or syscall ABI changes;
no pipes/redirection; `kernel.dev.dbg_1` remains minimal.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Execution ring | Userspace vs kernel commands | Userspace CLI programs on `kernel.dev` | | Userspace (2026-12-29) |
| Utility set | Synthetic `workload` vs 6 practical CLI programs + shell `&` | `dd`, `cp`, `grep`, `sha256sum`, `lz4`, `sort` + shell `&`/`jobs`/`wait` | | Practical utilities + shell `&` (2026-12-29) |
| `memfs` & `fshost` limits | Upgrade `memfs` (VMO-backed hierarchical + truncate) & `fshost` (`CONNECTIONS=64`) vs leave small | Upgrade first in Step 1 | | As recommended (2026-12-30) |
| `lz4` frame format | Standard LZ4 Frame Format (`0x184D2204`, `B.Indep=1`) vs custom | Standard LZ4 Frame Format | | Standard format (2026-12-30) |

## Steps

1. **Upgrade `memfs` to VMO-backed hierarchical tmpfs and widen `fshost` connections**
   - Why now: `/vfs/tmp` currently holds at most 16 flat 2 KiB files without `FileTruncate`, and
     `fshost` caps clients at 8 connections; every subsequent utility and concurrent shell test
     depends on removing those ceilings.
   - Failing test first: write `memfs_filesystem_test` and `memfs_server_test` covering nested
     directory creation, path lookup, `FileTruncate`, non-empty directory unlink refusal,
     refcounted unlink-while-open recycling, the capacity, and the rights each request needs.
   - Verification: both pass on host; `kernel.dev` boots and passes `shell_tests`
     `/vfs/tmp` checks; `./ours check` clean.
   - Commit: `feat(system): upgrade memfs to VMO-backed tree and raise fshost connections`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

2. **Add shared userland app utilities (`//system/app/common`)**
   - Why now: All six utilities share `u64`/size parsing, formatting, path checks, RAII VMO mapped
     buffers, RAII worker thread groups, and iterative directory walking.
   - Failing test first: host cases for text, paths, whole files and the tree walk, the last two over
     stand-ins for the `fsio` calls; in the guest, `test/guest_checks.cpp` for memory and threads and
     for the file calls against real servers.
   - Verification: the host cases pass, plain and under ASan; the shell runs the guest checks at boot
     on the default, `up` and `low-mem` machines; `./ours check` clean.
   - Commit: `feat(app): add shared userland app helpers`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

3. **Add background job control (`&`, `jobs`, `wait`) to `system/app/shell`**
   - Why now: Enables running compute and I/O utilities simultaneously from `ours> ` once tools land.
   - Failing test first: write `shell_jobs_test` covering trailing `&` parsing, places and a full
     table, the order of reports, and waiting, over a fake kernel that has processes.
   - Verification: `shell_jobs_test` passes on host; both `kernel.dev` and `kernel.dev.dbg_1` boot
     and pass shell checks, `check_jobs` with real processes among them; each row of the jobs table
     typed at an emulator; `./ours check` clean.
   - Commit: `feat(shell): add background jobs with &, jobs, and wait`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

4. **Implement `dd` (`//system/app/dd`) and package into `kernel.dev`**
   - Why now: First I/O-intensive utility and the data generator (`zero`, `pattern`, `lines`) that
     produces multi-MiB test inputs for all remaining tools.
   - Failing test first: write `dd_test` covering CLI key=value parsing, invalid/missing option
     errors, deterministic `pattern` and `lines` output, and throughput formatting.
   - Verification: `dd_test` passes on host; `kernel.dev` boots with `/boot/bin/dd`, which the shell's
     `check_dd` runs at each boot; each row of the `dd` table typed at an emulator; `./ours check`
     clean.
   - Commit: `feat(app): add dd block copy and data generator`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

5. **Implement `cp` (`//system/app/cp`) and package into `kernel.dev`**
   - Why now: Second I/O-intensive utility (metadata + multi-file copy).
   - Failing test first: write `cp_test` covering option parsing, destination path resolution,
     directory self-copy cycle rejection, and each row of the `cp` table in `DESIGN.md`.
   - Verification: `cp_test` passes on host; `kernel.dev` boots with `/boot/bin/cp`, which the shell's
     `check_cp` runs at each boot; each row of the table typed at an emulator; `./ours check` clean.
   - Commit: `feat(app): add cp file and recursive directory copy`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

6. **Implement `grep` (`//system/app/grep`) and package into `kernel.dev`**
   - Why now: Completes the three I/O-intensive utilities with read-heavy tree scanning.
   - Failing test first: write `grep_test` covering streaming chunk-boundary line matching, `-i`,
     `-n`, `-c`, `-q`, files without trailing newlines, and each row of the `grep` table in
     `DESIGN.md`.
   - Verification: `grep_test` passes on host; `kernel.dev` boots with `/boot/bin/grep`, which the
     shell's `check_grep` runs at each boot; each row of the table typed at an emulator; `./ours
     check` clean.
   - Commit: `feat(app): add grep text search utility`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

7. **Implement `sha256sum` (`//system/app/sha256sum`) and package into `kernel.dev`**
   - Why now: First compute-intensive utility (pure integer CPU compute + `-j` parallelism).
   - Failing test first: `wire_test` learns the FIPS 180-4 example of a million bytes and messages in
     pieces; write `sha256sum_test` covering each row of the `sha256sum` table in `DESIGN.md`.
   - Verification: both pass on host, `sha256sum_test` under TSan too; `kernel.dev` boots with
     `/boot/bin/sha256sum`, which the shell's `check_sha256sum` runs at each boot; the sums of all of
     `/boot` are the host's; `./ours check` clean.
   - Commit: `feat(app): add multi-threaded sha256sum utility`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

8. **Add freestanding `vendor/lz4` target and implement `lz4` (`//system/app/lz4`)**
   - Why now: Second compute-intensive utility (HC compression + large working-set memory access)
     using standard interoperable independent-block LZ4 frames.
   - Failing test first: write `lz4_test` covering each row of the `lz4` table in `DESIGN.md`, with
     frames another system's `lz4` made.
   - Verification: `lz4_test` passes on host, under TSan too; `kernel.dev` boots with
     `/boot/bin/lz4`, which the shell's `check_lz4` runs at each boot; the frames made in the guest
     are the host's `lz4`'s, and the other way round they are read; `./ours check` clean.
   - Commit: `feat(app): add multi-threaded lz4 compression utility`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

9. **Implement `sort` (`//system/app/sort`) and package into `kernel.dev`**
   - Why now: Completes the three compute-intensive utilities (VMO page-fault + memory-bandwidth +
     multi-thread merge sort).
   - Failing test first: write `sort_test` covering each row of the `sort` table in `DESIGN.md`, and
     equivalence against `std::sort` on any number of threads.
   - Verification: `sort_test` passes on host, under TSan too; `kernel.dev` boots with
     `/boot/bin/sort`, which the shell's `check_sort` runs at each boot; what it makes is what the
     host's `sort` makes; `./ours check` clean.
   - Commit: `feat(app): add multi-threaded sort utility`.
   - Done 2026-12-30; what was verified is in `STATUS.md`.

10. **End-to-end QEMU & monitor verification and record `RESULT.md`**
    - Why now: Prove all six utilities, `memfs`, `btreefs` (`/vfs/disk`), and shell `&` work
      together end-to-end on `kernel.dev` with clean monitor metrics and zero object leaks.
    - Verification: boot `kernel.dev` (diskless and with a formatted disk image), exercise the full
      pipeline (`dd` -> `sort` -> `lz4` -> `lz4 -d` -> `sha256sum`, `cp -r`, `grep -r`, concurrent
      background compute + I/O), inspect live counter rates and live VMO/thread/process counts, and
      write `.agents/tasks/userland-workloads/RESULT.md`.
    - Commit: `docs(tasks): record userland-workloads results`.
    - Done 2026-12-30; what was run and measured is in `RESULT.md`.

## Files

- `system/service/memfs/{BUILD.gn,filesystem.hpp,filesystem.cpp,server.hpp,server.cpp,memfs.cpp,test/BUILD.gn,test/filesystem_test.cpp,test/server_test.cpp}` (modified/created)
- `system/service/fshost/fshost.cpp` (modified)
- `system/app/common/{BUILD.gn,include/app/*.hpp,src/*.cpp,test/*}` (created)
- `system/app/shell/{BUILD.gn,shell.cpp,shell_jobs.hpp,shell_jobs.cpp,test/BUILD.gn,test/shell_jobs_test.cpp}` (modified/created)
- `system/app/dd/{BUILD.gn,copy.hpp,copy.cpp,dd.cpp,generator.hpp,generator.cpp,request.hpp,request.cpp,test/{BUILD.gn,copy_test.cpp,generator_test.cpp,request_test.cpp}}` (created)
- `system/app/cp/{BUILD.gn,copy.hpp,copy.cpp,cp.cpp,request.hpp,request.cpp,test/{BUILD.gn,copy_test.cpp,request_test.cpp}}` (created)
- `system/app/grep/{BUILD.gn,grep.cpp,pattern.hpp,pattern.cpp,request.hpp,request.cpp,scanner.hpp,scanner.cpp,search.hpp,search.cpp,test/{BUILD.gn,request_test.cpp,scanner_test.cpp,search_test.cpp}}` (created)
- `system/lib/wire/{include/wire/sha256.hpp,test/wire_test.cpp}` (modified)
- `system/app/sha256sum/{BUILD.gn,request.hpp,request.cpp,sha256sum.cpp,sums.hpp,sums.cpp,test/{BUILD.gn,request_test.cpp,sums_test.cpp}}` (created)
- `build/secondary/vendor/lz4/{BUILD.gn,freestanding/{assert.h,stdlib.h}}` (modified/created)
- `system/lib/libc/include/stddef.h` (modified)
- `system/app/lz4/{BUILD.gn,codec.hpp,codec.cpp,compress.cpp,decompress.cpp,frame.hpp,frame.cpp,lz4.cpp,request.hpp,request.cpp,run.hpp,test/{BUILD.gn,frame_test.cpp,request_test.cpp,run_test.cpp}}` (created)
- `system/app/sort/{BUILD.gn,order.hpp,order.cpp,request.hpp,request.cpp,run.hpp,run.cpp,sort.cpp,sorted_lines.hpp,sorted_lines.cpp,test/{BUILD.gn,order_test.cpp,request_test.cpp,run_test.cpp,sorted_lines_test.cpp}}` (created)
- `kernel/products/image/dev/BUILD.gn` (modified)
- `BUILD.gn` (modified to register new host tests in `//:host_tests`)
- `.agents/tasks/userland-workloads/{DESIGN.md,PLAN.md,RESULT.md}` (created)

## Test plan

1. Host tests (`./ours test` / `tools/ours/test/host.py`): all nine new host test suites
   (`memfs_filesystem`, `memfs_server`, `app_common`, `shell_jobs`, `dd`, `cp`, `grep`, `sha256sum`, `lz4`, `sort`) plus
   all existing host tests pass under plain and sanitizer builds.
2. Static hygiene (`./ours check`): `clang-format`, `clang-tidy`, `./ours docs`, and comment/doc
   checks pass cleanly on all modified and new files.
3. Boot checks (`./ours test`): `kernel.dev` and `kernel.dev.dbg_1` boot cleanly and pass all
   startup checks.
4. Target end-to-end verification in QEMU (`kernel.dev` with 4 SMP CPUs, both diskless and with a
   formatted volume-group disk):
   - `dd in=lines out=/vfs/tmp/data.txt bs=4096 count=256` creates a 1 MiB file in `/vfs/tmp` and
     prints throughput.
   - `sort -j 4 /vfs/tmp/data.txt /vfs/tmp/sorted.txt` produces sorted output without error.
   - `lz4 -9 -j 4 /vfs/tmp/sorted.txt /vfs/tmp/sorted.lz4` then `lz4 -d -j 4 /vfs/tmp/sorted.lz4
     /vfs/tmp/restored.txt` round-trips with identical `sha256sum` digests.
   - `cp -r /boot /vfs/tmp/boot` copies the BootFS tree; `grep -r -c ELF /vfs/tmp/boot` finds
     matching binaries.
   - `dd in=pattern out=/vfs/disk/big.bin bs=4096 count=1024` exercises `btreefs` + `virtio-blk`
     and elevates `irq.interrupts`. It needs a larger volume than `./ours disk volume-group` makes,
     which is 2 MiB, or a smaller `count`.
   - Concurrent `sha256sum -j 2 -n 4 -r /boot &` alongside `dd in=pattern out=/vfs/disk/mix.bin ...`
     with `jobs` and `wait` completes cleanly with exit 0 and returns live VMO/thread/process counts
     to baseline.
