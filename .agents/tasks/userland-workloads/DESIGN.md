# userland-workloads: practical userland CLI utilities for monitor analysis and ecosystem growth

**Date**: 2026-12-29
**Status**: Implemented

## Problem

`./ours monitor` visualizes per-CPU busy share and 54 kernel counters across scheduling, memory,
dispatcher objects, timers/interrupts, and syscalls, yet `kernel.dev` currently ships only two CLI
programs under `system/app/` (`shell` and `pci-rescan`). There are no realistic, sustained
userspace I/O-intensive or compute-intensive workloads to drive the system while observing the
monitor, nor basic userland utilities for copying, searching, hashing, compressing, or sorting
files.

Inspecting the existing userspace stack also surfaced three concrete limits that block practical
workloads:

1. `system/service/memfs` (`/vfs/tmp`) is a flat pool of 16 static 2 KiB byte arrays with no
   subdirectories, no `FileTruncate`, and `MAX_CONNECTIONS = 8`. Without an attached disk
   (`/vfs/disk`), no utility can store even a single BootFS binary or multi-MiB dataset in `/vfs/tmp`.
2. `system/service/fshost` caps concurrent client connections at `CONNECTIONS = 8`. Running several
   concurrent background programs (each cloning `/vfs` through `fsio::spawn`) exhausts that table.
3. `system/app/shell` launches every program synchronously in the foreground, so an I/O utility and
   a compute utility cannot be run side by side from the prompt to observe scheduling interference.

## Goals and non-goals

Goals:

- Add six practical, permanent CLI utilities under `system/app/`, packaged into `kernel.dev`'s
  `/boot/bin/`:
  - I/O-intensive: `dd`, `cp`, `grep`.
  - Compute-intensive: `sha256sum`, `lz4`, `sort`.
- Add trailing `&` background execution and `jobs` / `wait` builtins to `system/app/shell` so
  workloads can run concurrently.
- Upgrade `memfs` to a VMO-backed hierarchical tmpfs with `FileTruncate` and widen `fshost`'s
  connection table so all six utilities work at multi-MiB scale both with a disk (`/vfs/disk`) and
  without one (`/vfs/tmp`).
- Keep all pure parsing, directory-tree, hashing, framing, and sorting logic testable on the host
  via `host_test()` in `//:host_tests`.

Non-goals:

- No kernel or syscall ABI changes.
- No shell pipes (`|`), redirection (`>`), globbing, or full POSIX compatibility.
- No changes to `kernel.dev.dbg_1`'s minimal BootFS package list.
- No floating-point or SIMD instructions in userspace (`//system:user.standalone` builds with
  `-msoft-float -mno-sse`).

## Design

### 1. System prerequisites: `memfs` and `fshost`

#### `memfs` (`system/service/memfs`)

Three parts, each owning one invariant:

- **`memfs::Filesystem`** (`filesystem.hpp`): the directories and files and the files' bytes. It
  keeps a fixed pool of 128 nodes, each with a name of up to `prot::io::MAX_NAME_LENGTH` bytes, a
  parent, and a count of the connections open on it. A node, and a file's bytes with it, lasts
  until its name is gone *and* nobody has it open.
- **`memfs::OpenNode`**: one connection's hold on a node, move-only. Its destructor lets go, so a
  connection that ends in any way gives its node back.
- **`memfs::Server`** (`server.hpp`): the connections, and ours.io over them.

A file's bytes are in one VMO, made at the first write and as large as the whole filesystem may
hold (`CAPACITY`, 64 MiB). A VMO gives a page memory only when it is written, so the size costs
nothing and no write has to grow it. Truncating closes the VMO. This replaces the first draft's
`Resizable` VMO grown in powers of two: it needs no growth step, so a write has one fewer way to
fail and one fewer system call.

All files together hold at most `CAPACITY`, counted in whole pages of each file's size. Without a
limit, one program that writes without end takes the machine's memory.

What each request does, by the state of the node it names. `R` is a node whose name is gone while
a connection still has it open.

| Request | Nothing there | Directory | File | `R` directory | `R` file |
|---|---|---|---|---|---|
| Open | NotFound | bound | bound | reached by no name | reached by no name |
| Open, MaybeCreate | made, bound | bound | bound | in it: NotFound | cannot happen: a file has no entries |
| Open, MustCreate | made, bound | AlreadyExists | AlreadyExists | in it: NotFound | as above |
| Open, FileTruncate | NotFound | InvArgs | bound, then emptied | as Open | as Open |
| Open through it (`x/y`) | NotFound | goes on | NotDir | NotFound | the connection closes |
| Unlink | NotFound | freed, or `R` when open; NotEmpty with entries | freed, or `R` when open | in it: NotFound | as above |
| Read, Write | cannot happen: a connection has a node | the connection closes | served | as Directory | served, same bytes |
| ReadDirents | as above | its entries | the connection closes | `.` alone | the connection closes |
| Last connection ends | as above | stays | stays | freed | freed, bytes given back |

An `R` directory has no entries: Unlink refuses one that has, and nothing can be made in it after.

What can fail, and what is left:

| Step | Answer | Left behind |
|---|---|---|
| No node free for a creation | NoResource | nothing made |
| No connection row free | NoResource | nothing made: the row is looked for first |
| The Loop will not watch the channel | NoResource | a file just made stays, empty; no file is emptied, since that comes after |
| The write fits in part | Ok, `actual` short | the bytes that fit |
| The write does not fit at all | NoSpace | nothing changed |
| The VMO cannot be made or written | the kernel's status | the size is unchanged |

The rights are checked in ioservice's order, with one difference: FileTruncate without WriteBytes
is AccessDenied, as btreefs answers it. FileAppend is NotSupported: ignoring it would overwrite the
file from its start.

There is one thread, on one Loop, so no two requests interleave.

Two defects of the flat pool go with it: Unlink did not ask for ModifyDirectory, so a read-only
connection could remove files; and a connection open on a removed file read and wrote whichever
file took its slot next.

#### `fshost` (`system/service/fshost`)

Raise `CONNECTIONS` from `8` to `64` (`SLOTS = 66 <= PORT_MAX_OBSERVERS`). No protocol or routing
changes.

### 2. Shared userland app support (`system/app/common`)

A program has no heap, no `printf` and no `std::thread`, and `fsio` is for one thread. What the six
utilities need because of that is in a private library, namespace `app`, headers `<app/*.hpp>`. A
program depends on one of two targets: `common:pure` (host and user), or `common:runtime` (user
only), which has all of it.

| Header | Target | What it gives | What can go wrong |
|---|---|---|---|
| `text.hpp` | pure | `parse_u64`, `parse_byte_size` (`4096`, `4K`, `1M`, `2G`), `format_u64`, `format_hex`, `format_rate` (`29257 KiB/s`), `is_printable`; a result is a `Text<N>`, held in place | NONE for anything that is no number or does not fit a u64 |
| `arguments.hpp` | pure | `Arguments`: the next argument, or the value of an option, attached (`-j4`) or the next argument (`-j 4`), for `sha256sum`, `lz4` and `sort` | NONE when there is none, or no number in the range |
| `path.hpp` | pure | `Path`, always absolute and clean: `parse`, `name`, `push`, `pop`, `is_at_or_below` (for `cp -r` into itself) | NotFound for a relative path, BadPath past 1024 characters or for a name that is none |
| `file.hpp` | runtime | `File`, a connection that closes itself; `read_all` into a buffer, `read_block` until a block is full, `write_all` | BufferTooSmall when the file goes on, NoSpace when the server takes no more, else what the server answers |
| `stream.hpp` | runtime | `Input` and `Output`: a file read or written from its begin to its end, for `lz4` and `sort`; the output is opened, which empties it, by the first write | A `Failure`: what was being done, with which file, and why |
| `tree_walk.hpp` | runtime | `TreeWalk`: one entry a call, a directory before what is in it | A directory that cannot be read, is 16 deep or has too long a path is one failure with its path, and the walk goes on past it |
| `mapped_buffer.hpp` | runtime | `MappedBuffer`: zeroed memory that takes frames as it is touched | InvArgs for 0 bytes, else what the kernel answers |
| `parallel.hpp` | runtime | `parallel_for(vma, tasks, workers, work)`: `work(task, worker)` once a task on up to 16 threads, the caller among them | A thread that cannot be started leaves its tasks to the others; the return value says how many there were |

Why it is shaped so:

- `Path` rather than free `join_path` and `is_same_or_descendant`: those are right only on clean
  text, which a type can promise and a `string_view` cannot.
- `parallel_for` rather than a `ThreadGroup`: every use here is "these N chunks, on `-j` threads",
  and a function that returns after the last call leaves no order of start, submit and join to get
  wrong. The calling thread works too, so `-j 1` starts no thread.
- `TreeWalk` is asked for the next entry rather than given a callback, so `cp` keeps its own state
  in plain locals and can make a directory before the walk opens the source's.
- No shortcut through `fsio::get_backing_memory`: a VMO's size is whole pages and no call of the
  protocol says how long a file is, so a program that mapped one could not tell the file from the
  padding after it. Files are read by `fsio::read` until it returns 0.
- `vma` is passed in: the program's root region is a startup handle that can be taken once, by
  `main`.
- A thread's stack is 128 KiB (`WORKER_STACK_SIZE`) with an unmapped page below it. What `lz4` needs
  most decides: a table of 64 KiB and the calls around it.

### 3. Background jobs in the shell (`system/app/shell`)

A line that ends in `&` starts its program and gives the prompt back. `jobs` lists what runs, `wait`
waits. A job is one such program, numbered from 1; it has nothing to do with the kernel's Job
object.

| The user types | No such job | It runs | It has ended and was not reported |
|---|---|---|---|
| `prog args &` | Starts it, prints `[1]` | Starts another, `[2]`; with 16 running, says so and starts nothing | The same; a full table reports the ended ones first, and their places are free |
| Enter, or any command, once it is done | Nothing | Nothing | `[1] done prog args (exit=0)`, and the number is free |
| `jobs` | Prints nothing | `[1] running prog args` | `[1] done ...` |
| `wait 1` | `shell: no job 1` | Waits; whatever else ends meanwhile is reported too | `[1] done ...` |
| `wait` | Returns at once | Waits for every job, reported in the order they end | `[1] done ...` |
| `exit` | Leaves | Lists it and leaves; the program runs on | `[1] done ...`, leaves |

An `&` belongs at the end of the line, as a word or as the end of the last one (`prog&`). An `&`
that ends any other word, or has no command before it, is refused rather than handed to the program
as an argument. Only programs run in the background: `echo x &` looks for a program named `echo`.

Mechanism (`shell_jobs.{hpp,cpp}`, host-tested over the fake kernel):

- `JobTable` has 16 places. A place holds the process handle and the command as typed, so two `dd`
  can be told apart; its index is the job's number, which is not stored.
- Every job arms one wait for `Terminated` on one port, under its number. A prompt then costs one
  poll of the port however many jobs run, and `wait` sees them in the order they end, which waiting
  on one handle after another would not. A place is freed only by its own packet, so no packet can
  outlive its job and name the next one with that number.
- `Command::parse` splits off the `&`.

Limits, as for a program in the foreground: nothing stops a program or a `wait` once it has begun,
since the shell does not read keys meanwhile and has no `kill`. A job's end is said at the next
prompt, not while a line is being typed.

### 4. Practical I/O-intensive utilities (`system/app/`)

All three binaries run on `kernel.dev` via `fsio` and report concise summaries via `ort::debug_line`:

1. **`dd`** (`//system/app/dd`):
   - Usage: `dd in=<path|zero|pattern|lines> out=<path|null> [bs=<size>] [count=<n>] [seed=<n>]`.
     A path starts with `/`, so no file can be taken for one of the words.
   - `bs` is 4096 unless given and at most `1M`; `count` is in blocks. A block is always whole,
     unless the input ends in it.
   - `zero`, `pattern` and `lines` are data made up on the spot, in place of a `/dev/zero`; `null`
     drops what it is given. `pattern` is SplitMix64, which nothing compresses. `lines` is lines of
     64 bytes: a key of 8 hexadecimal digits to sort by, then five words out of sixteen, which
     compress and can be searched for. Both are a function of the seed and the position alone, so
     the same bytes come out whatever `bs` is.

   | Case | Output file | Printed | Exit |
   |---|---|---|---|
   | All of it is copied, or the input ends before `count` | Holds just what was copied | `dd: 1048576 bytes in 36 ms, 29257 KiB/s` | 0 |
   | The first block cannot be read | As it was: it is opened, and emptied, only then | `dd: reading in= failed: NotFound`, then the line above for 0 bytes | 1 |
   | It cannot be opened, or a later block fails | Holds what came before | `dd: writing out= failed: NoSpace`, then the line above for the whole blocks copied | 1 |
   | An operand is wrong or missing | As it was | What is wrong, and the usage | 2 |

   - Refused as wrong, too: made-up data without `count`, since it has no end and nothing stops a
     program; `in` and `out` naming one file, which would be emptied before it is read; `seed` where
     nothing uses it; more than 1 PiB.
   - Monitor profile: sustained sequential VFS/disk I/O (`irq.interrupts` on `/vfs/disk`,
     `syscall.calls`, `schedule.context_switches`, lower CPU busy during block waits).

2. **`cp`** (`//system/app/cp`):
   - Usage: `cp [-r] <source> <target>`. A target that is a directory takes the copy in, under the
     source's name.
   - A path is a directory when it can be listed. Anything else is tried as a file, so what is wrong
     with it is what the server says to the copy, and there is one place that reports it.
   - Files go through a block of 64 KiB; `-r` walks the source with `TreeWalk`, which keeps it to 16
     directories deep.

   | Case | Target | Printed | Exit |
   |---|---|---|---|
   | All of it is copied | A file there is replaced; a directory there keeps what else it has | `cp: 2320117 bytes in 157 ms, 14355 KiB/s, files: 41, directories: 3` | 0 |
   | Something cannot be read | It is left out and the rest is copied; a file that breaks off keeps the blocks before | `cp: reading /svc/x failed: NotFile` for each, then the line above | 1 |
   | Something cannot be written | The copy ends there; what was copied stays | `cp: writing /vfs/tmp/x failed: NoSpace`, then the line above | 1 |
   | A directory without `-r`, onto itself, or into itself; a target path that is too long | As it was | Which of them | 1 |
   | An argument is wrong or missing | As it was | What is wrong, and the usage | 2 |

   - A failure to write ends the copy and one to read does not: a full or read-only target answers
     the same to every file after it, while an unreadable file says nothing about the next.
   - Monitor profile: multi-file metadata + data I/O storm (`Open`, `ReadDirents`, `Read`, `Write`,
     `Close`, `dispatcher.channel.create`, `syscall.calls`, `schedule.context_switches`).

3. **`grep`** (`//system/app/grep`):
   - Usage: `grep [-r] [-c] [-n] [-i] [-q] <text> <path>...`. Options can be written together and
     anywhere; `--` ends them. The text is 1 to 255 characters taken as they are, not a regular
     expression; `-i` folds the case of ASCII letters only.
   - `Scanner` finds the lines in chunks of any size, so a line may be longer than the block. The
     search (Knuth, Morris and Pratt) looks at each byte once and needs nothing of the chunks gone
     by but a number. The first 1024 bytes of a line are kept to show; one that goes on ends in
     `...`.

   | Case | Printed | Exit |
   |---|---|---|
   | A line has the text | The line; `/path:` before it with `-r` or two paths; `12:` with `-n` | 0 |
   | The line has control characters | Not the line, but `grep: /path: binary lines, not shown: 2` once for the file | 0 |
   | No line has it | Nothing | 1 |
   | Something cannot be read | `grep: reading /x failed: NotFound` for each, and the rest is searched; a file that breaks off has its lines before that printed, but no count | 2 |
   | A directory without `-r` | `grep: /boot is a directory, which takes -r`, and the rest is searched | 2 |
   | An argument is wrong or missing | What is wrong, and the usage | 2 |

   - `-c` prints `/path:3` for each file in place of the lines, 0 included, and `-q` neither. Of the
     two, `-q` wins.
   - Unless the arguments were wrong, the last line is `grep: 2388217 bytes in 98 ms, 23753 KiB/s,
     lines: 34, files: 24 of 42`: files with such a line, of the files read to their end.
   - `-q` reads everything, where other systems' `grep -q` ends at the first line found: here it is
     for a load that lasts without a serial console that slows it down.
   - Monitor profile: read-heavy metadata walk + small-block VFS reads (`syscall.calls`,
     `schedule.context_switches`, low CPU busy).

### 5. Practical compute-intensive utilities (`system/app/`)

All three perform file I/O on the main thread and dispatch pure integer/memory compute across `-j N`
worker threads via `parallel_for` (no `fsio` calls from workers):

4. **`sha256sum`** (`//system/app/sha256sum`):
   - Usage: `sha256sum [-r] [-j <threads>] [-n <rounds>] <path>...`, 1 to 16 threads and 1 to 10000
     rounds, 1 of each when not given. `-j4` and `-j 4` are the same, options can be written together
     and anywhere, and `--` ends them.
   - The hash is `wire::Sha256`, the one the tree had for method ordinals, which learned to take a
     message in pieces. A second one would be the same 64 rounds twice.
   - Files are taken 16 at a time. The main thread reads a block of 256 KiB of each that goes on,
     then `parallel_for` hashes those blocks, and so on until all have ended. The memory is 4 MiB
     whatever the files are, and a file shorter than a block is closed before the next is opened.
   - One file hashed once is a chain that only one thread at a time can go along, so `-j` helps with
     several files or with `-n`. The last line says how many threads there really were.
   - `-n` hashes each block that many times over one read. The rounds are compared: they differ only
     when memory or a thread's registers changed under the program, so a long load is a check of the
     kernel too.

   | Case | Printed | Exit |
   |---|---|---|
   | A file is hashed | `<64 hex digits>  /path`, as other systems' `sha256sum`; in the order of the paths, whatever `-j` is | 0 |
   | Something cannot be read, or breaks off | `sha256sum: reading /x failed: NotFound` for each as it is found, and the rest is hashed | 1 |
   | A directory without `-r` | `sha256sum: /boot is a directory, which takes -r`, and the rest is hashed | 1 |
   | The rounds of a file differ | `sha256sum: /x: its rounds gave different sums`, and no sum for it | 1 |
   | An argument is wrong or missing | What is wrong, and the usage | 2 |

   - Unless the arguments were wrong, the last line is `sha256sum: 85132000 bytes in 409 ms, 202895
     KiB/s, files: 1, threads: 4`; the bytes count once for each round.
   - Monitor profile: pure CPU-bound integer compute pushing CPU busy dials to 100%, with minimal
     syscalls during hashing; oversubscribing `-j` > SMP drives `schedule.preempt_past`,
     `schedule.context_switches`, and `schedule.steals`.

5. **`lz4`** (`//system/app/lz4`, `//vendor/lz4:lz4_freestanding`):
   - Usage: `lz4 [-d] [-1..-12] [-j <threads>] [-b 64K|256K|1M|4M] <input> <output>`. Level 1, one
     thread and blocks of 256 KiB when not given. Options can be written together and anywhere, and
     the last of two that disagree wins. `-d` with a level or `-b` is refused: the file has both.
   - The compressor is `vendor/lz4` (`lz4.c`, `lz4hc.c`, `xxhash.c`) without a C library and without
     `malloc`: each thread works in its part of one `MappedBuffer`. Level 1 is the fast compressor,
     2 to 12 the thorough one, as upstream has it.
   - Levels 10 to 12 keep a table of 64 KiB on the stack, which is all that a program's first thread
     has unless its file asks for more (`PT_GNU_STACK`). `lz4` asks for `app::WORKER_STACK_SIZE`, what
     the threads of `parallel_for` have. A page of stack takes memory only once it is touched.
   - It writes the standard LZ4 frame, with independent blocks and a checksum of the content, byte for
     byte as other systems' `lz4 -B4` to `-B7` do. A block that would not get shorter is stored.
   - It reads those, and frames with checksums of the blocks, with the content's size or without a
     checksum. It refuses blocks that depend on each other (`lz4 -BD`), dictionaries, and anything
     after the frame.
   - The main thread reads a batch of blocks (4 MiB, or a block for each thread when that is more),
     `parallel_for` packs or unpacks them, and the main thread writes them in order. The checksum of
     the content is a chain: a task beside the blocks when compressing, and the main thread's work
     when decompressing, since what it needs is only there then.

   | Case | The output | Printed | Exit |
   |---|---|---|---|
   | All went well | The frame, or the content | `lz4: 8388608 bytes in 1393 ms, 5879 KiB/s, compressed: 2097615 bytes, threads: 4` | 0 |
   | The input cannot be read, is no frame, or is damaged in the first batch | As it was | `lz4: reading /x failed: <why>`, and the last line | 1 |
   | It breaks off or is damaged later, or a checksum, the size or what follows is wrong | The batches before that | The same | 1 |
   | The output cannot be written | What fitted | `lz4: writing /y failed: NoSpace`, and the last line | 1 |
   | No memory to work in | As it was | `lz4: getting memory failed: NoMemory`, and the last line | 1 |
   | An argument is wrong or missing, or both files are the same | As it was | What is wrong, and the usage | 2 |

   - The rate is of the content in both directions, so that they compare.
   - Monitor profile: heavy compute (especially HC levels `-9`/`-12`) combined with large VMO
     working sets, spiking CPU busy, `mem.page_faults`, `pm.node.local.*`, and `dispatcher.vmo/vma`.

6. **`sort`** (`//system/app/sort`):
   - Usage: `sort [-r] [-u] [-n] [-j <threads>] <input> [<output>]`, one thread when not given.
     Options can be written together and anywhere. Without an output the lines go to the console, cut
     and left out as `grep` does.
   - Lines go by their bytes, as other systems' `sort` has them in the C locale. With `-n` they go by
     the number they start with (blanks, `-`, digits, `.`, digits), whatever its length, and 0
     without one; lines with the same number go by their bytes. `-u` keeps one of the lines that are
     the same, with `-n` of those with the same number, the first in the input. `-r` turns the whole
     order round.
   - The order tells any two lines apart, those that are alike by where they are. So there is one
     right result, and neither the algorithm nor `-j` shows in it.
   - The file is read whole into a `MappedBuffer`, 256 MiB at most, and closed. Each step after that
     is a `parallel_for` over pieces, up to four for each thread there can be:
     1. Find the lines: count those that begin in each piece of the text, which says where each
        piece's lines go, then write them down. A line is 16 bytes: where it is, its size, and a key
        of 8 bytes, its first ones or its number, which tells most lines apart without the text.
     2. Sort each piece of the lines in place.
     3. Merge pieces two by two into a second array of the same size, and back, until there is one.
        A thread does not merge two runs but fills one piece of the result: a binary search finds
        which lines of the two runs belong there. So the last round, which is one merge, is work for
        all threads too.
   - Only then is the output opened, so it may be the input. It is written in blocks of 256 KiB.

   | Case | The output | Printed | Exit |
   |---|---|---|---|
   | All went well | The lines, each with a `'\n'`, the last too; nothing for an empty file | `sort: 8388608 bytes in 1013 ms, 8083 KiB/s, lines: 131072 of 131072, threads: 4` | 0 |
   | The input cannot be read, or has more than 256 MiB | As it was | `sort: reading /x failed: <why>`, and the last line | 1 |
   | The output cannot be written | What fitted, also when it was the input | `sort: writing /y failed: NoSpace`, and the last line | 1 |
   | The kernel refuses the memory | As it was | `sort: getting memory failed: NoMemory`, and the last line | 1 |
   | The machine runs out of memory while it works (T-0040) | As it was | The shell's `sort exited with -1028`: the program is ended by a page fault | -1028 |
   | An argument is wrong or missing | As it was | What is wrong, and the usage | 2 |

   - `lines: 99 of 131072` says how many are left with `-u`.
   - Monitor profile: large VMO allocation and page faulting, high memory bandwidth, and
     multi-thread work fan-out (`mem.page_faults`, `pm.node.local.*`, `dispatcher.vmo/vma/thread`,
     `schedule.steals`, CPU busy).

## Alternatives considered

1. **Single synthetic `workload` binary (`cpu-spin`, `io-dummy`)**:
   - Rejected by the user in favor of practical standalone utilities that both exercise `./ours
     monitor` realistically and build out `ours`'s long-term userland software ecosystem.
2. **Leave `memfs` at 16 x 2 KiB static arrays and require a QEMU disk for all large file tests**:
   - Rejected because `./ours emu start` boots without a disk by default; leaving `/vfs/tmp` unable
     to hold even one copied binary or compressed file makes `dd`, `cp`, `lz4`, and `sort` unusable
     in the default boot flow.
3. **Custom compression format or hand-rolled compressor instead of `vendor/lz4`**:
   - Rejected: `vendor/lz4` is already vendored under BSD-2-Clause with native `LZ4_FREESTANDING=1`
     support, and standard LZ4 independent-block frames interoperate with host tools while
     parallelizing cleanly.
4. **Make `fsio` internally mutex-locked for multi-threaded I/O**:
   - Rejected for this change: `fsio` is intentionally single-threaded today, and keeping I/O on
     the main thread with pure-compute workers cleanly separates I/O and compute phases for monitor
     analysis without modifying `//system/lib/fsio`'s contract.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Execution ring | Userspace CLI programs vs kernel `GKTL_COMMAND`s | Userspace programs on `kernel.dev` | | Userspace (2026-12-29) |
| Utility shape | Single synthetic `workload` tool vs 6 practical standalone utilities + shell `&` | 6 practical utilities (`dd`, `cp`, `grep`, `sha256sum`, `lz4`, `sort`) + shell `&`/`jobs`/`wait` | | Practical utilities + shell `&` (2026-12-29) |
| Upgrade `memfs` & `fshost` limits first | Upgrade `memfs` to VMO-backed hierarchical tmpfs + `fshost` `CONNECTIONS=64` vs require disk & limit concurrency | Upgrade `memfs` and `fshost` in Step 1 so every utility works out of the box with or without a disk | | As recommended (2026-12-30) |
| A limit on what `/vfs/tmp` holds | None vs 64 MiB for all files together | 64 MiB: a runaway writer gets NoSpace instead of the machine's memory | | Told to the user 2026-12-30, no objection |
| `lz4` archive format | Standard LZ4 Frame Format (independent blocks) vs custom simple header | Standard LZ4 Frame Format (`0x184D2204`, `B.Indep=1`) using vendored `lz4` + `xxhash` | | Standard format (2026-12-30) |

## Testing and verification

- **Host unit tests** (wired into `//:host_tests` and run via `./ours test`):
  - `memfs_filesystem_test` and `memfs_server_test`: every cell of the two tables above, the second
    through ours.io on a real Loop over the shared fake kernel, the test being every client.
  - `host_contract_test`: the fake kernel's new VMO calls, held to the real kernel's behaviour by
    the same cases `syscall_contract` runs in the guest.
  - `app_common_test`: byte-size parsing (`K`/`M`/`G`, overflow/invalid rejection), `u64` / hex /
    rate formatting, path join & self-containment checks.
  - `shell_jobs_test`: what an `&` means at each place of a line, and every cell of the jobs table
    above that is not the shell's own `if`.
  - `dd_test`: operands, right and wrong; made-up data against the published SplitMix64 numbers, and
    the same whatever the block; every row of the `dd` table over a stand-in for the `fsio` calls.
  - `cp_test`: arguments, right and wrong; where a copy goes, and what is refused; every row of the
    `cp` table over the same stand-in, which tells files from directories.
  - `grep_test`: arguments, right and wrong; the lines found, the same for chunks of every size and
    as searching each line by itself finds; every row of the `grep` table over the same stand-in,
    against what is written to the console.
  - `wire_test`: the FIPS 180-4 examples (empty, `"abc"`, two blocks, 1M `'a'`), and the same sum
    from pieces of every size.
  - `sha256sum_test`: arguments, right and wrong; every row of the `sha256sum` table, and the same
    output from 1, 2, 3 and 16 threads. `parallel_for` runs on the host's threads there
    (`common/test:over_host_threads`), so the TSan run sees what the threads share.
  - `lz4_test`: arguments, right and wrong; frames made by another system's `lz4` read, and written
    byte for byte; every level, block size and number of threads gives back what it took; a frame cut
    short anywhere, or with any one bit wrong, never gives other content; every row of the `lz4`
    table.
  - `sort_test`: arguments, right and wrong; every two of a list of lines in every order; texts of
    all sizes on 1 to 16 threads against `std::sort`; every row of the `sort` table but the page
    fault.
- **Target verification in QEMU**:
  - `./ours check` (clang-format, clang-tidy, docs, comment hygiene) and `./ours test` (both dev
    images boot and pass existing tests).
  - Interactive QEMU verification on `kernel.dev` (both diskless `/vfs/tmp` and disk-attached
    `/vfs/disk`): generate data with `dd`, sort with `sort -j 2`, compress/decompress with
    `lz4 -9 -j 2` / `lz4 -d`, verify byte-for-byte identity with `sha256sum`, copy `/boot` with
    `cp -r`, search with `grep -r -c`, run concurrent compute + I/O via `&` / `jobs` / `wait`,
    and confirm distinct counter signatures and zero live VMO/thread/process leaks via `./ours
    monitor`.

## Open questions

None
