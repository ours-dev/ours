# userland-workloads: six command-line programs that load the system, and what they needed

**Date**: 2026-12-30

## Delivered

On `feat/userland-workloads`, not merged:

| Commit | What |
|---|---|
| `f80e315bd` | `/vfs/tmp` is a tree of files held in VMOs, 64 MiB together; `fshost` serves 64 connections |
| `370556d2f` | `//system/app/common`, what the programs share |
| `a9264295f` | `&`, `jobs` and `wait` in the shell |
| `fd17c3a9c` | `dd`: copies blocks, makes data up |
| `eefeda075` | `cp`: a file, or a directory with `-r` |
| `de4e1d2ab` | `grep`: a text in files and directories |
| `9feddce4b` | `sha256sum`: files at once on up to 16 threads, `-n` rounds |
| `b5f06c68b` | `lz4`: the standard frame, both ways, levels 1 to 12 |
| `b92e946bb` | `sort`: lines by bytes or by number |

All six are in `kernel.dev` under `/boot/bin`. `STATUS.md` has what each step verified.

## Verification

`./ours test --profile verify` on `b92e946bb` does not pass: it stops at the machine with one CPU. The
machines after that were run one by one:

| | Boots, dbg and rel | Kernel tests |
|---|---|---|
| 4 CPUs | pass | 303 passed, 18 skipped |
| 1 CPU | pass | hang in the deadline scheduler's tests (T-0043); without those suites 191 passed, 111 skipped |
| 2 CPUs, 128 MiB | pass | 288 passed, 32 skipped, 1 failed: a fairness test known to fail now and then (T-0026) |
| 4 CPUs, kernel under UBSan | pass | 303 passed, 18 skipped |

The host tests passed, 252 of 252, plain and under ASan with UBSan, LSan and TSan. Neither failure
comes from here: in `kernel/` the branch changes only the list of programs in the image.

The rest ran on `kernel.dev` (rel) under QEMU with 4 CPUs. Every sum and count was held to one worked
out on the host by itself: `dd`'s lines made again in Python, and sorted there.

### The six together

`dd` makes a file, `sort` orders it, `lz4 -9` compresses that and `lz4 -d` gives it back; `sha256sum`,
`grep -c` and `cp -r` check it. Then all six at once in the background, four threads each where they
have threads, and `wait`. Two rounds, the second over the files of the first.

| | `/vfs/tmp`, no disk | `/vfs/disk` |
|---|---|---|
| Data | 8 MiB, `/boot` copied (45 files) | 128 KiB, `/boot/meta` copied (17 files) |
| Results that were wrong | none | none |
| Exit codes that were not 0 | none | none |
| Still running at `jobs` | 5 of 6 | 5 of 6 |
| Alive after round 2 against round 1 | the same | the same |

On a disk that keeps its writes (`./ours disk gpt`, attached without `snapshot=on`) the files and the
copied directory were right after a restart of the machine too.

On a full volume, `dd`, `cp`, `lz4` and `sort` said `NoSpace` and ended with 1, and the files from
before were still right.

### Against the monitor

The monitor needs kernel counters that are not committed yet. So this ran on this branch plus the
kernel changes of `feat/monitor-page`, built apart from both.

What 4 MiB more cost, against what the code says (4072 bytes of data a message, a reply to each):

| Program | Messages, foreseen | Counted | Page faults, foreseen | Counted |
|---|---|---|---|---|
| `dd` | 2176 | 2176 | 0 | 0 |
| `cp` | 4352 | 4352 | 0 | 0 |
| `grep` | 2176 | 2176 | 0 | 0 |
| `sha256sum` | 2080 | 2080 | 0 | 0 |
| `sort -n` | 4140 | 4140 | 1536 | 1536 |

For `cp` and `grep` the first figure written down was 4120 and 2060, for messages that are all full.
It left out that both read in blocks of 64 KiB, which end with a message that is not.

What the page showed, each program over and over for 5 seconds on 8 MiB in `/vfs/tmp`:

| Load | Busy, CPU 0 to 3 (%) | System calls/s | Switches/s | Page faults/s | Messages/s | Waiting for locks (ms/s) |
|---|---|---|---|---|---|---|
| `dd` | 41 42 36 0 | 44838 | 22254 | 40 | 11135 | 0.1 |
| `cp` | 58 54 12 0 | 48747 | 24224 | 68 | 12125 | 0.1 |
| `grep` | 50 65 1 0 | 35998 | 17783 | 105 | 8901 | 0.8 |
| `sha256sum -n` | 99 99 99 100 | 238 | 117 | 18 | 54 | 0.3 |
| `lz4 -9` | 79 88 57 61 | 14785 | 7345 | 1227 | 3656 | 5.9 |
| `sort -n` | 73 71 31 30 | 28223 | 14063 | 2700 | 6963 | 13.2 |
| all six | 100 99 99 99 | 33253 | 10120 | 1140 | 8232 | 14.5 |

- So each kind of load has a face of its own: the three that move data are messages and switches, on
  little more than one CPU's time; `sha256sum` is CPU alone; `lz4` and `sort` are both, with page
  faults for their buffers.
- Summed back over the whole run, the page's rates gave the counts read directly to the last one:
  51 processes made and ended, 300 threads, 33635 page faults, 1283041 system calls, 317702 messages.
- Before and after, 12 processes, 13 threads, 58 VMOs, 12 VMAs and 2116 objects of the kernel's caches
  were alive.
- Fifteen commands, right ones and refused ones of all six programs, six times each: nothing more was
  alive after any of them.

A disk costs far more than memory. 256 KiB in blocks of 4 KiB:

| | Time | Interrupts | Messages | Carried by them |
|---|---|---|---|---|
| written to `/vfs/tmp` | 0.04 s | 279 | 276 | 262 KiB |
| written to `/vfs/disk` | 4.01 s | 26906 | 19964 | 20428 KiB |
| read from `/vfs/disk` | 0.92 s | 7999 | 5428 | 5535 KiB |

Not measured: a machine with more than 4 CPUs, real hardware, and an NVMe disk.

## Deviations from the design

- The monitor was not run on this branch's own kernel, for the reason above.
- `cp -r /boot /vfs/disk` was not possible: `/boot` has 2.7 MB, and the volume the disk maker lays out
  has 2 MiB. `/boot/meta` was copied there instead.
- What the steps changed in the design is in `DESIGN.md`, which was kept up to date with each.

## Found along the way

Found in this step:

- T-0041: a `./ours disk volume-group` image loses its volume group at the first write to its volume,
  whose data the maker lays over the header. Nobody saw it because `DISK=` drops what is written. An
  image with the data past the header came through a restart.
- T-0043: at least four tests of the deadline scheduler cannot run on one CPU, where a Deadline thread
  that spins never lets the test go on. So the `verify` profile fails.
- T-0042: with programs exchanging messages, 1% of the kernel's small objects are allocated without
  the node's lock. The monitor points at it.
- The records of steps 6 to 9 claimed, from counters that this branch's kernel never updates (T-0011),
  that no object of the kernel's caches was left. They are corrected; the check above is the real one.

Found in the steps before, all open:

| Ticket | What |
|---|---|
| T-0023 | `fsio::list` returns only the first page of a directory |
| T-0024 | `btreefs` ignores `max_bytes` of ReadDirents |
| T-0025 | the checks of an Open are written out three times |
| T-0027 | `fsio::write` refuses more than one message carries |
| T-0028 | `profile` typed by its bare name cannot start its worker |
| T-0029 | a full btreefs volume cannot be emptied |
| T-0030 | btreefs writes get slower as the volume fills; the table above is in it |
| T-0031 | `btreefs` opens a file as a directory and a directory as a file |
| T-0040 | a program that runs out of memory is ended by a page fault |

## Not done

- No boot check attaches a disk, so what is said of `/vfs/disk` was tried by hand.
- No command removes a file (T-0032), and none stops a background job.
- The branch is not merged. This directory moves to `.agents/tasks/archive/` once it is.
