# counter-export: kernel counters read by user space through read-only VMOs

**Date**: 2026-12-18
**Status**: Accepted

## Problem
The kernel defines about 48 counters with `GKTL_COUNTER` (`kernel/lib/gktl/include/gktl/counter.hpp`),
named as dotted paths (`schedule.steals`, `pm.node.local.hit`, `dispatcher.vmo.create`). They are
the system's measurement samples, and only the kernel can read them. User space needs them, behind
a capability: whoever does not hold the token reads nothing.

The user ruled out a system call for this (2026-12-18) and asked for the Zircon shape: the kernel
hands user space memory it can map, and the handle is the token. Two further constraints came from
the user in the same conversation: the hot path stays a direct per-CPU access, with no extra
indirection, and the VMO gains as little new state as possible.

## Goals and non-goals
Goals:

- User space reads a counter's live per-CPU values with plain loads from a read-only mapping: no
  system call, no copy.
- `gktl::Counter::add()` and friends are untouched: still one `%gs`-relative access.
- The capability is a handle: two read-only VMO handles minted by the kernel for the first process
  and routed onward by init.

- A user-space service serves the counters as a directory tree, so that a program can read a counter
  by name or by enumerator, read a whole group at once, and complete a name from a prefix.

Non-goals:

- The naming rule that makes the tree uniform (`port.observer.*` against `dispatcher.port.*`): the
  tree is built from the names as the kernel gives them.
- Per-counter access control: the token covers every counter. A directory narrowed to one group
  gives a narrower capability without a new mechanism.
- A shell command that reads the counters.

## Design
### Storage stays where it is
Each CPU's counters are the first bytes of its per-CPU unit: `__cpu_local_start` is page aligned and
`__gktl_counter_start` follows it with nothing between (`kernel/kernel.ld`). The kernel keeps writing
them through `%gs:` as today. What changes is that the counter section is padded to a whole page, so
the pages that hold counters hold nothing else, and a reader of those pages sees no other per-CPU
state.

### One VMO over every CPU's counter pages
One VMO whose pages are the counter pages of every CPU's unit, in CPU order: byte
`cpu * stride + index * 8` is CPU `cpu`'s count of the counter whose descriptor has that index.
`stride` is the padded counter section size. The units sit in different places (per NUMA node, or in
the paged window), so the VMO is a list of runs, not one run. The frames belong to the units and are
never freed: units are built once for all `MAX_CPU` CPUs and kept for life, a CPU that goes offline
keeps its unit (`CpuLocal::for_each_unit`).

Built by `counter_export::make_counts()` (`kernel/lib/counter_export`, see "Where the VMOs are
made"): it translates each
page of each CPU's counter storage (`gktl::Counter::storage_base(cpu)`, `storage_bytes()`) to a
physical page, joins a page onto the run before it when they touch, and creates a `Cached` physical
VMO over the runs. Units whose pages are together give one run per CPU; a layout needing more than
`MAX_RUNS` runs is refused with `InvArgs` rather than truncated. The handle's rights lack Write.
`Counter::offset()` is a counter's byte offset inside a CPU's part, so a reader needs nothing else
from the kernel but the descriptor VMO of a later step.

The VMO is `VmObjectPhysical`, the existing "memory this object does not own", extended from one run
to a list of runs. It is already always pinned, cannot be cloned or sliced (`create_child` accepts a
paged object only), and has no page ownership to release when it dies. A window onto one run is the
list of length one, so every existing user is unchanged.

The list lives inside the object as a fixed array of `MAX_RUNS` entries and a count, so making one
allocates nothing but the object. `MAX_RUNS` is `MAX_CPU`: the longest list anyone asks for is a run
per CPU, and the bound is the number of CPUs the kernel is built for. A longer list is refused with
`InvArgs` when the object is made (user decision, 2026-12-18: no dynamic allocation for the list).

### Whether a mapped physical VMO is cached
A physical VMO mapped by a program was installed whole and uncached (`VmaDispatcher::map()`): it
assumed device memory, "since no resource grants RAM". The counters are RAM that the kernel also maps
cached through the physmap, and one frame under two cache attributes is undefined on x86. Only the
creator knows what the memory is, so the creator says: `VmObject::Flags::Cached`, given to
`VmObjectPhysical::create`, is kept in the VMO's existing flag word and the mapping reads it. Without it a window maps uncached as today, so every existing window is
unchanged and nothing new is refused at creation. The kernel does not look at the memory to check,
and the `vmo_create_physical` system call has no such option: it still makes uncached windows only,
and still answers AccessDenied for RAM.

### Where the VMOs are made: `counter_export`, wrapped by userboot
The two VMOs are built by their own kernel library, `//kernel/lib/counter_export`
(`counter_export::make_counts()` and `make_names()`, each a `Result<Arc<mm::VmObject>, Status>`), not
by `VmoDispatcher`. The library depends on `gktl` (the storage and descriptors) and on `mm` (to turn
a unit's pages into runs, and to make the physical and the paged object); it knows nothing of
dispatchers, handles or rights. userboot wraps each result with `VmoDispatcher::create()`, which
takes an already-built `VmObject`, and masks the handle's rights with `COUNTERS_RIGHTS` (Read, Map,
Duplicate, Transfer; never Write): the rights of a handle are the hand-off's to say, not the
object's.

This is how Zircon does it: its counters library owns the two VMOs and userboot only wraps them in
handles. The layering note that userabi touches dispatchers only is relaxed for this one hand-off,
as `//kernel/mm` is already a dependency of userabi for the boot package's frames; `VmoDispatcher`
keeps no knowledge of counters. Each call makes a new object over the same pages (the counts) or a
new copy (the names); nothing is kept between calls, so there is no initialisation order. userboot
calls each once.

| Choice | Alternatives | Decision |
|---|---|---|
| Who builds the VMOs | `VmoDispatcher` members (the first version); free functions in `kernel/object`; a `CounterDispatcher` object | a kernel library that returns `VmObject`s. A `VmoDispatcher` member makes the generic class know the counters; the free functions keep userabi to dispatchers only but still put counters in the object layer; a `CounterDispatcher` could not give its VMOs to a program without a system call |
| Where the rights are set | in the factory; in userboot | userboot, since the factory has no handle |
| `VmoDispatcher::create_physical(runs, options)`, `VmoPhysicalOptions` | remove; keep | remove (the user's call, 2026-12-19): nothing but `vmo_runs_test` used them, and that test builds `VmObjectPhysical` itself and wraps it with `VmoDispatcher::create()` |

### Capability and hand-off
Two VMOs, both without Write, handed to userboot as bootstrap handles as the crash record and the
ACPI tables are: `HandleType::VmoCounters` (0xe3, the counts, `make_counts`) and
`HandleType::VmoCounterNames` (0xe4, a paged copy of the descriptors behind a `CounterTable` header,
`make_names`). Their layout is ABI, in `system/public/ours/counters.hpp`. The kernel hands
both or neither, since a count without its name means nothing, and a machine that cannot make them
still boots. userboot forwards them to init, which keeps them. A reader folds the per-CPU words by the
descriptor's type (Sum, Min, Max).

### Routing: `ours.boot.Counters`
One protocol with one method, `Get`, whose Ok reply carries both handles (`counts@20`, `names@24`, 28
bytes): a route is one capability, and a holder of one VMO without the other holds nothing to read.
`prot/counters.hpp` is its codec (`prot::counters`), `prot/counters_client.hpp` its client
(`get()` over /svc, `get(connection)`). init serves it with a `CountersServer`, apart from the
`ResourceServer`s because their reply carries one handle; the connection handling is the same.
`realm.cpp` binds it as a built-in listed in `builtins.json`, and routing is the only gate: the root
answers every Get that reaches it, so a component can read the counters only if a manifest offers it
the protocol. The dev image offers it to `routing_checks` alone.

The descriptors and the storage slots pair up by index, so `make_names` refuses to export
unless there are as many of one as of the other (BadState): an index that named the wrong slot would
label a count with another counter's name. Today there are 49 of each.

Counterpart: Zircon `kernel/lib/counters/counters.cc` makes two VMOs, a descriptor VMO and a
per-CPU arena VMO (`VmObjectPaged::CreateFromWiredPages` over a static arena in `.bss`), and its
counters go through a per-CPU pointer. Here the arena is the units themselves, so no pointer. (From
memory; the Zircon source was not re-read for this document.)

### The service: a directory tree, `counters`
`//system/service/counters` is a component. It maps both VMOs read only (`ours.boot.Counters`),
checks the table (`counters::check_table`), builds an index of the names and serves a directory
`counters` over ours.io (`ioservice::NodeHandler`). Its manifest exposes the directory with rights
`r*`; the capability a client holds is that directory, narrowed by routing like any other.

Worked example, the counters `dispatcher.vmo.create`, `dispatcher.vmo.destroy`, `schedule.steals`:

```text
/counters                      directory   entries: dispatcher/ schedule/ .group
/counters/dispatcher           directory   entries: vmo/ .group
/counters/dispatcher/vmo       directory   entries: create destroy .group
/counters/dispatcher/vmo/create   file     Read -> "7\n"      (the value when read, decimal and newline)
/counters/dispatcher/vmo/.group   file     Read -> "create 7\ndestroy 3\n"
/counters/.group                  file     Read -> "dispatcher.vmo.create 7\n..." (names from the group)
```

| Behaviour | Rule |
|---|---|
| Read of a counter file | the live fold of the per-CPU words, rendered when read; the offset slices the rendering |
| Fold | Sum is the wrapping sum, Max the greatest, Min the least non-zero (a CPU that never saw the counter holds 0) |
| `.group` | one file per directory, "name value\n" a counter below it, named from that directory; whole lines only |
| Open | read-only: a write, execute, update-attributes or modify-directory bit is AccessDenied; `.group` is only the last segment and not under a counter; a counter with more path is NotDir; anything else unknown NotFound |
| Listing | children in name order, then `.group`; dotted spellings are not names |
| Memory | fixed arrays; 128 counters, 256 tree nodes; a name set that does not fit refuses at start |

### The index: a segment trie, typed views, and the set that owns it
`counters::Index` (`//system/lib/counters`) splits each counter's name at its dots into segments,
keeps siblings sorted, and numbers the counters depth first. Two things follow from the numbering: a
group is a contiguous run of counters, so reading a group is one pass over a slice, and a prefix
completes by walking to its directory and offering the children that begin the typed word.

A node is handed out as what it is (a group's children are a `std::ranges` view, so a pipeline takes
them straight from `group.children()`; the tree is not copyable, since its views point into it): `Index::Group` (children, `child(segment)`, `counters()`,
`relative_name`), `Index::Counter` (`index()`, `type()`) or, where either may be, `Index::Entry`
with `as_group()`/`as_counter()`. A directory therefore cannot be asked for a counter's place or
kind, which used to answer with an out-of-range slot. `build` returns `Result<void, BuildError>`
with the status and the descriptor it refused, so there is no separate "refused" state to read after
the call, and a refused build leaves only the root. It builds in place, not by value: the index is
about 12 KB of fixed arrays, so a factory returning `Result<Index>` would move that on every return.

`counters::CounterSet` owns the `Index` and the `Reader` together and is built from one `Layout`
(the table and descriptors) and the counts' bytes. The index of a descriptor is the place of its
count, so a tree and a reader from two different VMOs would give a counter another's value; the set
is the one place that pairs them, checks that the counts are a stride a CPU, and offers
`value(Counter)`, `write_counter_file` and `write_group_file`. A counter or group of another tree is
a caller bug (`is_of` says so) and traps rather than reading a count that is not its own. The fold of
counts into a value is `Reader::fold`, constexpr over a range of counts and checked by
`static_assert`; only reading the words is left to run time. The handler and the service program
hold a `CounterSet`, not an index and a reader. Nothing in the library completes a prefix by itself:
the client does it from a directory listing and `counters::Completions`.

The text of the two file kinds has one home, `counters/file_text.hpp`: a counter's file is
"<decimal>\n", a group's is a line "<name> <value>\n" for each counter, and the writer and the parser
of each are side by side. A writer returns the text it wrote as a view of the buffer, or none when
there is no room, not a length with 0 for failure. `GroupText::parse` checks a whole group file once (a name, one space, a
number and a newline on every line, no blank line) and `lines()` is then a range that cannot fail.
Paths (`path.hpp`) and completions (`completions.hpp`) are their own headers; `Completions::of`
copies the prefix (none past `MAX_NAME_BYTES`, which no name reaches), so what is typed need not
outlive it. Every part is bytes
and arithmetic only, so it builds in every toolchain and is tested on the host.

### The enumerator, generated from the kernel
`counters::Counter` is an `enum class` with one enumerator per counter in the kernel's sources,
(`schedule.steals` is `ScheduleSteals`), written at build time into `counters/ids.hpp` by
`gen_ids.py` from the `GKTL_COUNTER` and `GKTL_COUNTER_DEFINE` lines under `//kernel` (excluding the
tests), with each counter's name and type in `COUNTER_INFOS`. The action's depfile lists every file
and directory the script looked at, so editing a counter's line, or adding a source file, reruns it.
The index of a descriptor is the link order and is not stable, so a client never uses an enumerator
as an index: it uses the name, and `routing_checks` checks the enumerators against the descriptors of
the kernel it booted, both ways (a stale enum fails the boot).

### The client
`counters::Client` (`counters/client.hpp`) keeps only the mount's path. `value(name)`,
`read_group(group, buffer)` (a `Result<GroupText>`) and `complete(prefix, buffer)` (a
`Result<Completions>`) are each an open and the reads that follow, over `fsio`; they return their
answer, not fill a parameter. The text a client speaks is in `counters/path.hpp`, `file_text.hpp`
and `completions.hpp`, bytes only and tested on the host; `client.cpp` is the only part that makes
calls, and it builds only for user toolchains.

### init's handle budget: charged by use
Adding two components to the dev image broke `HANDLES_FOR_CLIENTS >= 256`: init charged each
component the worst case of 15 directory uses. `init::DirectoryUses` is now a pool of
`MAX_DIRECTORY_USES_TOTAL` (32) taken one at a time as `Realm::run` pairs each use, so a component
is charged what its manifest uses; the first use past the pool is refused with a log line naming
the component and the directory. The dev image uses about 21.

## Alternatives considered
- **A new query protocol** (`ours.counters.Query`: lookup, complete, read group). Rejected: it is a
  second capability beside the directory, and every operation it offers is a path in the tree.
- **`Index::build` as a factory returning `Result<Index>`.** Rejected: the index is about 12 KB, so
  it would be moved on every return; `build` stays in place and carries its refusal in the result.
- **A hand-written enumerator.** Rejected: it goes stale silently; generating it from the sources
  and checking it against the booted kernel makes a stale one fail the boot.
- **Lowering the 256 floor or raising the per-process quota** to fit two more components. Rejected:
  the floor is what a client needs, and the quota is the kernel's; charging by use removes the cause.
- **Merging the checks into `routing_checks`.** Rejected: it already has 15 directory uses and
  `fsio::MAX_BINDINGS` is 16, so it cannot take another; a checker component of its own does.
- **A snapshot system call** (`counter_read(resource, ...)`, a new System resource slot as the token).
  Rejected by the user: no system call.
- **A static arena in the kernel image with a per-CPU pointer** (Zircon's shape). Rejected: the hot
  path gains an indirect read.
- **One VMO per CPU.** Works, but makes the capability N handles and N mappings for one measurement.
- **A paged VMO that adopts the frames** (`VmObjectPaged`). Needs the copy-on-write tree to learn
  that a page is borrowed, and its destruction path frees pages to the allocator, which would free
  the live per-CPU units. That is new state in the tree's most delicate code.
- **A third `VmObject::Type`.** Another type means another branch in every `as<>()` site and the
  mapping dispatch, for what is a physical window with several runs.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Door to user space | system call; VMO | VMO | paused | VMO, 2026-12-18 |
| Counter storage | move out of the units; leave in the units | leave in the units | paused | leave, 2026-12-18 |
| VMO kind | new Type; paged with borrowed pages; extend Physical | extend Physical to several runs | paused | "avoid new states where existing ones serve", 2026-12-18; weighed here |
| Storage of the run list | `ktl::Vec`; fixed array | fixed array of `MAX_CPU` entries | paused | "no vector, a static array", 2026-12-18 |
| Cache policy of a mapped physical VMO | stored flag; derived from the memmap; chosen by the mapper | stored flag, the creator's `VmoFlags::Cached` | paused | "add a Cached to Options", 2026-12-18; first derived from `pfn_valid`, replaced |
| Descriptor format, handle types | own layout; the kernel's 64-byte records behind a header; two types or one with an argument | header plus the kernel's records; two types (0xe3, 0xe4) | paused | "按方案做", 2026-12-19 |
| Routing to the service (`ours.boot.*`) | two protocols (counts, names), one each; one protocol whose reply carries two handles | two protocols, for no new server | paused | one protocol, two handles ("一个协议两句柄", 2026-12-19) |
| Shape of the user-space service | protocol; directory tree | directory tree | paused | "按方案做", 2026-12-19 |
| Name lookup and completion | none; trie index in a shared library | trie with depth-first counter numbers, in `//system/lib/counters` | paused | "用字典树或者啥的…支持补全", 2026-12-19 |
| Counter enumerators | hand written; generated from the kernel | generated | paused | "是，从内核生成", 2026-12-19 |
| init's handle budget | lower the client floor; raise the quota; charge by actual use | by actual use | paused | "按实际用量记账", 2026-12-19 |

## Testing and verification
- KTEST over a multi-run physical VMO: size, `lookup_contiguous` inside a run, across a gap
  (BadState), past the end (OutOfRange); the mapping installs every page on its own frame in run
  order.
- KTEST that a window maps cached exactly when its creator gave it `Cached`, whatever the memory is
  (the existing `VmaPhysical.MapsPhysicalWindowUncached` keeps passing).
- KTEST that a count added to CPU `c` with `Counter::add(c, n)` is read back through the VMO's frame
  at `c * stride + index * 8`.
- Boot both images with the `verify` skill; `ktest all` clean.
- Host tests: `counters` (index, set, fold, table, ids, file text, paths, completions: 46), `handler` (the directory
  served directly: 15), `directory_uses` (the pool: 4), `test_gen_ids.py` (the generator: 20).
- On target: `routing_checks` reads the table and checks every enumerator against the kernel's
  descriptors, both ways; `counters_checks` is offered only the `counters` directory and checks the
  listing, group files, a live counter, the refusals and the client library; `boot_check.py` requires
  `counters_checks: passed` on the release image.

## Open questions
- `test_gen_ids.py` is not run by any build or CI runner.
- Whether `pfn_valid()` is true for every frame a CPU unit can sit on in the paged fallback layout
  (frames from `alloc_frames`, so expected yes); a KTEST asserts it.
- Where the unit-page collector lives: the object layer (`kernel/object`), so that userabi touches
  dispatchers only (`layering.md`).
