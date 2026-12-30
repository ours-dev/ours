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
