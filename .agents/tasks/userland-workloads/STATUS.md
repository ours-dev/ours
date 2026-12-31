# userland-workloads: progress

**Date**: 2026-12-30

## Step 1: memfs and fshost (done)

| | Before | Now |
|---|---|---|
| `/vfs/tmp`: size of one file | 2 KiB | what is free of 64 MiB |
| `/vfs/tmp`: all files | 32 KiB | 64 MiB, then NoSpace |
| `/vfs/tmp`: names | 16 files, no directories | 127 files and directories, nested |
| `/vfs/tmp`: `FileTruncate` | not there | empties the file and gives its memory back |
| `/vfs/tmp`: connections | 8 | 64 |
| `/vfs`: connections | 8 | 64 |

Two defects of the old memfs went with it, since the states that allowed them no longer exist:

- A connection without ModifyDirectory could unlink. Every request now checks the right it needs.
- A connection to a removed file read and wrote the file that took its slot. A connection now holds
  its node (`memfs::OpenNode`), so the node is not free while it is open.

Verified:

- Host: 39 cases in `//system/service/memfs/test`, plain and under ASan with UBSan. Eight deliberate
  breaks of the code each failed a case.
- `VmoReadsZeroUntilWrittenAndKeepsItsBounds` runs against the fake kernel on the host and against
  the real one in `syscall_contract`, so the VMO the host tests use answers as the kernel's does.
- Guest: `check_vfs_tmp` in `shell_tests.cpp` on the default, `up` and `low-mem` machines. With
  fshost still at 8 connections it failed on `32 connections to /vfs at once`, and only there.
- Filling `/vfs/tmp` twice by a temporary check: 64 MiB then NoSpace on 512 MiB, about 2.2 s each
  (some 29 MiB/s through 4 KiB messages); 60 MiB then NoMemory on 128 MiB. Both times the second
  fill reached the same size, so removing a file gives its memory back.

Not covered: `/vfs/disk` was not booted with a disk, and nothing in `btreefs` changed.

Found and not fixed: T-0023 (`fsio::list` stops after one page), T-0024 (`btreefs` ignores
`max_bytes`), T-0025 (the checks of an Open are written three times). T-0023 is in the way of
`cp -r` and `grep -r` (steps 5 and 6) if they list through `fsio::list`.

## Step 2: what the utilities share (done)

`//system/app/common`, as section 2 of `DESIGN.md` has it. No program uses it yet; `dd` (step 4) is
the first. No kernel code and no other library changed.

Verified:

- Host: 31 cases in `//system/app/common/test`, plain and under ASan with UBSan, among all 245 host
  test programs. The file calls are answered by stand-ins there.
- Guest: `test/guest_checks.cpp`, run by the shell at each boot, on the default, `up` and `low-mem`
  machines, dbg and rel: four threads that each wait for the others, 200 rounds of 100 tasks, a
  stack's guard page, memory given back, a 300,000-byte file written and read whole, a walk of 80
  files over two replies and of `/boot`.
- Eighteen deliberate breaks of the code: fourteen failed a host case, and four failed the boot.

The guest checks found what the host cases had missed: `fsio::write` refuses more bytes than one
message carries, though its declaration says it writes part of them (T-0027). `app::write_all` cuts
its data itself, and the stand-in now refuses the same.

Not covered: a walk over `/vfs/disk`, since no machine was booted with a disk, and a directory whose
connection breaks while a real server is listing it.

## Step 3: background jobs in the shell (done)

`prog &`, `jobs` and `wait [job]`, as section 3 of `DESIGN.md` has them. In code: `shell_jobs.{hpp,cpp}`
(the table and what an `&` means), and in `shell.cpp` the start of a program and the wait for it are
two functions now, so that the background uses the first alone. The shared fake kernel learned
processes: one the test makes and ends, `Terminated`, and `object_get_info`. No kernel code changed.

Verified:

- Host: 15 cases in `//system/app/shell/test`, plain and under ASan with UBSan, among all 246 host
  test programs. Twelve deliberate breaks each failed a case; the one about the last place did so
  only after a case for it was added.
- Guest: `check_jobs` in `shell_tests.cpp`, with two real processes, on the default, `up` and
  `low-mem` machines. Only rel runs it: dbg has no namespace to start them from.
- Typed at an emulator: each row of the table. Twenty `profile --worker &` in a row started 16 and
  refused 4; two programs left running by `exit` ended 130 ms after the shell.

Not covered: starting in the background on dbg, whose shell takes no input, so that nothing types at
it; and the typed path (`&`, `jobs`, `wait` in `shell.cpp`) at every boot, which was tried by hand
only.

Found and not fixed: T-0028 (`profile` typed by its bare name cannot start its worker).

## Step 4: dd (done)

`//system/app/dd`, in `kernel.dev` as `/boot/bin/dd`, as section 4 of `DESIGN.md` has it: `request`
(the operands), `generator` (the made-up data), `copy`, and a `main()` that prints. `common` gained
`read_block`, and its stand-in for the file calls is a target of its own that the programs' tests
share. No kernel code and no server changed.

Verified:

- Host: 24 cases in `//system/app/dd/test` and one more in `//system/app/common/test`, plain and under
  ASan with UBSan, among all 247 host test programs. Twenty deliberate breaks each failed a case; the
  one that read past the last block did so only after a case for it was added.
- Guest: `check_dd` in `shell_tests.cpp` at each boot of rel, on the default, `up` and `low-mem`
  machines: 300,000 bytes made, copied, and compared, and the exit codes 0, 1 and 2.
- Typed at an emulator: each row of the table, between `/vfs/tmp`, `/vfs/disk` and `/boot`, and in the
  background. After six runs as many processes, threads, VMOs and VMAs were alive as before.

Rates on rel under QEMU, for later comparison: `/vfs/tmp` 17 to 38 MiB/s, `/vfs/disk` 0.1 to 0.3 MiB/s
written and 0.7 to 1.0 read.

Found and not fixed: T-0029 (a full btreefs volume cannot be emptied, since truncating needs free
blocks) and T-0030 (btreefs writes get slower as the volume fills).

Not covered: a disk at any automatic check of `dd`; no boot check attaches one.

## Step 5: cp (done)

`//system/app/cp`, in `kernel.dev` as `/boot/bin/cp`, as section 4 of `DESIGN.md` has it: `request`
(the arguments), `copy` (`Plan`, which looks at the files and refuses, and `Copy`, which goes from
one failure to the next), and a `main()` that prints. `dd`'s class for an open file moved to
`common` as `app::File`, since `cp` needs the same. The tests' stand-in for the file calls learned to
tell files from directories, and the shell's `check_dd` and `check_cp` share two helpers. No kernel
code and no server changed.

Verified:

- Host: 23 cases in `//system/app/cp/test` and two more in `//system/app/common/test`, plain and under
  ASan with UBSan, among all 248 host test programs. Each of 22 deliberate breaks failed a case.
- Guest: `check_cp` in `shell_tests.cpp` at each boot of rel, on the default, `up` and `low-mem`
  machines: a file into a directory, that directory to a new name, the copy compared byte for byte,
  the exit codes 0, 1 and 2, and nothing left by what was refused.
- Typed at an emulator: each row of the table, `cp -r /boot /vfs/tmp` (41 files, 2.3 MB in some 155
  ms), to, from and within `/vfs/disk`, and three at once in the background. After six runs as many
  processes, threads, VMOs and VMAs were alive as before.

Found and not fixed:

- T-0031: btreefs does not look at the kind of node an Open asks for. `cp -r <directory>
  /vfs/disk/<file>` therefore ends with 0 and leaves files below a file, where no listing shows them;
  `/vfs/tmp` answers NotDir. `cp` does not work around it.
- T-0032: no command removes a file, so what `dd` and `cp` leave in `/vfs/tmp` stays until a restart.

`/vfs/tmp` holds 128 files and directories, itself among them. `/boot` takes 44, and `cp -r /counters` beside it
does not fit; step 10's sequence has to leave room for that.

Not covered: a disk at any automatic check of `cp`; no boot check attaches one.

## Step 6: grep (done)

`//system/app/grep`, in `kernel.dev` as `/boot/bin/grep`, as section 4 of `DESIGN.md` has it:
`request` (the arguments), `pattern` (the text looked for), `scanner` (the lines of one file),
`search` (the files, and what is printed), and a `main()`. Two things moved to `common`:
`app::is_directory` from `cp`, and `app::format_transfer`, how the last lines of `dd`, `cp` and
`grep` begin. No kernel code and no server changed.

Verified:

- Host: 25 cases in `//system/app/grep/test` and two more in `//system/app/common/test`, plain and
  under ASan with UBSan, among all 249 host test programs. Of 48 deliberate breaks 47 failed a case.
  The other changes nothing: it makes an empty line of the end of the file, and an empty line never
  has the text.
- Guest: `check_grep` in `shell_tests.cpp` at each boot of rel, on the default, `up` and `low-mem`
  machines, by exit code: a text only the shell's file has is found in all of `/boot` (0) and not in
  grep's own file (1); a directory without `-r`, a file that is not there, and no arguments (2).
- Typed at an emulator: each row of the table but a file that breaks off, which only the host tests
  have; `/vfs/disk`, `/svc` and `/counters`; and three at once in the background. Over six runs each
  on `/boot`, `/svc` and a path that is not there, as many processes, threads, VMOs and VMAs were
  destroyed as created.

Rate at an emulator, on 8 MiB of `dd in=lines` in `/vfs/tmp`: 26 MiB/s, with or without `-i`, where
`dd out=null` reads the same file with 37 MiB/s. Reading is most of it, so the byte loop stays plain.

Limits: a line typed at the shell has no quotes, so the text cannot hold a space there.
`grep -r <text> /counters` ends with 2, since `.names` and `.counts` in it cannot be read as files.

Not covered: a disk at any automatic check of `grep`; no boot check attaches one.

## Step 7: sha256sum (done)

`//system/app/sha256sum`, in `kernel.dev` as `/boot/bin/sha256sum`, as section 5 of `DESIGN.md` has
it: `request` (the arguments), `sums` (the files, the threads and what is printed), and a `main()`.
The plan had a new hash; the tree had one, `wire::sha256()`, so that learned to take pieces
(`wire::Sha256`) and is one thing still. It costs the compiler what it did: 7010 steps for a selector
of 34 bytes, 6946 before. For the tests, `common` has `parallel_for` over the host's threads, which
`lz4` and `sort` can use. No kernel code and no server changed.

Verified:

- Host: 14 cases in `//system/app/sha256sum/test` and three more in `wire_test`, plain, under ASan
  with UBSan and under TSan, among all 250 host test programs. Each of 40 deliberate breaks failed a
  case.
- Guest: `check_sha256sum` in `shell_tests.cpp` at each boot of rel, on the default, `up` and
  `low-mem` machines, by exit code: 40 rounds of one file on four threads agree (0), a directory of
  two batches (0), a directory without `-r` and a file that is not there (1), no arguments (2).
- Typed at an emulator: each row of the table but the rounds that differ, which only the host tests
  have. The sums of all 43 files in `/boot` are those the host's hashlib gives for the files the
  build made, on one thread and on four; so is that of 8 MiB of zeros. The same file has the same sum
  in `/vfs/tmp` and `/vfs/disk`. Two at four threads and a `dd` at once in the background all ended
  with 0. Over six runs with eight threads, as many processes, threads, VMOs and VMAs were destroyed
  as created.

Rates at an emulator with 4 CPUs, 200 rounds of `/boot/bin/shell`:

| Threads | KiB/s | Against one |
|---|---|---|
| 1 | 55306 | 1.0 |
| 2 | 105468 | 1.9 |
| 4 | 202895 | 3.7 |
| 16 | 199129 | 3.6 |

`-rj4 /boot` without `-n` is 1.25 times as fast as one thread: most of its time is reading, which one
thread does. A load that keeps the CPUs busy needs `-n`.

Not covered: a disk at any automatic check of `sha256sum`; no boot check attaches one.

## Step 8: lz4 (done)

`//system/app/lz4`, in `kernel.dev` as `/boot/bin/lz4`, as section 5 of `DESIGN.md` has it: `frame`
(the format), `codec` (what `vendor/lz4` does), `request` (the arguments), `files`, `compress`,
`decompress` and a `main()`. `//vendor/lz4:lz4_freestanding` is the library for programs of the
system. `sha256sum` and `lz4` share `app::Arguments`. No kernel code and no server changed.

Two things that were there had to change:

- A thread of `parallel_for` had 64 KiB of stack, and so has a program's first one. Levels 10 to 12
  keep a table of that size there. Built with 64 KiB, `lz4 -12` ends with a page fault, and
  `check_lz4` says so; it is 128 KiB for both.
- `system/lib/libc/include/stddef.h` had a `NULL` that only C++ knows. No C had used it before.

Verified:

- Host: 25 cases in `//system/app/lz4/test` and those of `app::Arguments`, plain, under ASan with
  UBSan and under TSan, among all 251 host test programs. Each of 53 deliberate breaks failed a case.
- Against another system's `lz4` 1.10.0: a file of 427532 bytes compressed in the guest at levels 1,
  2, 5, 9 and 12 has the sum of what that one makes. 36 frames it made, of six contents and with six
  sets of options, are read. 12000 of those damaged at random were read under ASan and UBSan without
  a report. None that has a checksum gave other content than it should; of those without
  (`--no-frame-crc`), some did, which nothing in them can show.
- Guest: `check_lz4` in `shell_tests.cpp` at each boot of rel, on the default, `up` and `low-mem`
  machines: its own file at level 12 on two threads and back, the same bytes (0); what is no frame
  and a file that is not there (1); no arguments (2).
- Typed at an emulator: each row of the table but NoSpace and NoMemory, which only the host tests
  have or, for NoMemory, nothing has. Through `/vfs/disk` and back. Two runs and a `sha256sum`, four
  threads each, at once in the background. Over six runs each of `-9 -j8`, `-dj8` and one that fails,
  as many processes, threads and VMAs were destroyed as created.

Rates at an emulator with 4 CPUs, KiB/s, for 8 MiB of `dd in=lines` in `/vfs/tmp`:

| Threads | `-1` | `-9` | `-12` | `-d` |
|---|---|---|---|---|
| 1 | 10096 | 2420 | 1445 | 7450 |
| 2 | 12529 | 4440 | 2553 | 7777 |
| 4 | 12525 | 5879 | 4445 | 7615 |
| Compressed to | 35% | 25% | 24% | |

At `-1` and with `-d` most of the time is reading and writing files, which one thread does, so more
threads hardly help. A load for all CPUs is `-9` or `-12`.

Not covered: a disk at any automatic check of `lz4`; no boot check attaches one.

## Step 9: sort (done)

`//system/app/sort`, in `kernel.dev` as `/boot/bin/sort`, as section 5 of `DESIGN.md` has it: `order`
(which line goes first), `sorted_lines` (the parallel sort), `request` (the arguments), `run` and a
`main()`. No kernel code and no server changed.

Two things moved to `system/app/common`, since a second program needs them: `lz4`'s `files` are
`app::Input` and `app::Output` in `stream.hpp`, and `grep`'s test for a line a terminal would obey is
`app::is_printable`. `lz4` says `getting memory failed` where it said `no memory to work in`.

Verified:

- Host: 27 cases in `//system/app/sort/test` and seven new ones of `common`, plain, under ASan with
  UBSan and under TSan, among all 252 host test programs. Of 65 deliberate breaks, 62 failed a case,
  one more does under ASan alone, and two change nothing one can see: a key of 7 bytes, and a search
  that ends one earlier.
- Against another system's `sort` (macOS, C locale): 1200 random runs under ASan and UBSan, with all
  eight sets of `-n`, `-r` and `-u` and 1 to 16 threads, gave the same bytes. So did 8 MiB sorted in
  the guest without options, with `-n` and with `-r`.
- Guest: `check_sort` in `shell_tests.cpp` at each boot of rel, on the default, `up` and `low-mem`
  machines: 4096 lines on two threads, each after the one before it; in place, round and back, the
  same bytes (0); a file that is not there (1); no arguments (2).
- Typed at an emulator: each row of the table but the memory refused, which nothing has. On
  `/vfs/disk`, in place. A `sort` of 16 MiB, an `lz4` and a `sha256sum`, four threads each, at once in
  the background. Over six runs each of `-nj8` and one that fails, as many processes, threads, VMOs
  and VMAs were destroyed as created.

Rates at an emulator with 4 CPUs, for 8 MiB of `dd in=lines` (131072 lines) in `/vfs/tmp`:

| Threads | By bytes, KiB/s | `-n`, KiB/s |
|---|---|---|
| 1 | 8605 | 3787 |
| 2 | 10118 | 5915 |
| 4 | 10674 | 8083 |

By bytes, most of the time is reading and writing the file, which one thread does. A load for all
CPUs is `-n`.

Limits:

- On the `low-mem` machine, a file of 24 MiB beside another of 16 in `/vfs/tmp` takes more memory than
  there is, and `sort` is ended by a page fault. It cannot do better: a program has no way to ask for
  memory before it touches it (T-0040). The files were as before.
- In place, an output that cannot be written whole has lost the rest, as with other systems' `sort`.
- No boot check attaches a disk.

## Step 10: all six together (done)

What was run and what came of it is in `RESULT.md`. No code changed.

Corrected here: the records of steps 6 to 9 said that no object of the kernel's caches was left after
the runs. That was read from the four `mem.object_cache` counters, which this branch's kernel never
updates (T-0011), so it said nothing. Step 10 measured it on a kernel that does update them, for all
six programs, and none was left.
