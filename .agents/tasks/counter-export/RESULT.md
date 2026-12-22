# counter-export: the kernel's counters served to user space as a directory

**Date**: 2026-12-19

## Delivered
Nothing is committed; everything is in the working tree.

- The kernel side (steps 1 to 5 of PLAN.md): a multi-run physical VMO, a counts VMO over every CPU's
  counter pages, a descriptor VMO, both handed to init through the bootstrap message, and the
  `ours.boot.Counters` protocol that routes them to a component.
- `//system/lib/counters`: `Index` (segment trie with typed group, counter and entry views),
  `Reader` (fold by type), `CounterSet` (the two, built from one layout), `check_table`, the file
  text, path and completion helpers and `Client`, and `gen_ids.py`, which writes
  `counters::Counter` from the kernel's `GKTL_COUNTER` lines (48 now).
- `//system/service/counters`: the `counters` component serving the directory `counters` (r*), with
  a `.group` file in every directory, and the `counters_checks` component that is offered that
  directory and nothing else.
- `init::DirectoryUses`: init charges handles by the directory uses a manifest makes, from a pool of
  32, instead of 15 per component.
- `routing_checks` checks the generated enumerators against the booted kernel's descriptors, both ways.

## Verification
- Build: full default build green.
- Host tests: all 191 executables found by `scripts/host_tests.py` pass after the last change, among
  them `counters` (35), `handler` (15) and `directory_uses` (4); `test_gen_ids.py` passes (20).
- Boot: `boot_check.py --no-tests`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped,
  8 of 8 required, including `counters_checks: passed (48 counters)`). The release log shows
  `counters: serving 48 counters of 16 CPUs`.
- Negative controls: a pool of 5 directory uses made init refuse `routing_checks`'s use of
  "boot-r" and the shell's use of "boot" with a log line (and the boot fail, as it should); one
  generated name corrupted made `routing_checks` and `counters_checks` fail on both directions of
  the enumerator check. Both were reverted and the boot is green again.
- Generator: an edit to a kernel source, and a new file in a kernel directory, each rerun `ids.gen`.
- `clang-tidy` on the nine new or changed `.cpp` files: no diagnostics. The eyesight, external
  reference and discouragement lints and `lint_docs.py` on the new files: clean.

A review pass for C-style code followed (2026-12-19), with the same results: all 191 host tests, both
boots (rel 8/8 required, `counters_checks: passed (48 counters)`), `clang-tidy` clean. It changed:
`Index::children()` is a forward range and `find`/`insert`/path building split names with
`std::views::split`; counts fold with `std::ranges::fold_left` over a lazy per-CPU view (one read a
word); numbers go through `std::from_chars`/`std::to_chars`; bytes are `std::span<std::byte const>`
(`Reader`, `read_layout`) with `bytes_of()` for the io calls; the handler's cookie is a `Cookie` type;
`NodeId` converts with `std::to_underlying`; two ternaries became `if`. What stays C-style is imposed
by an API: the `char[10]` buffers of `ort::decimal`, and the four `reinterpret_cast`s at the memory
boundary (mapped counts, descriptors, a word, `bytes_of`).

A design-level pass followed (2026-12-19), at the user's go-ahead after the idiom pass changed no
design. `Index` hands out typed `Group`/`Counter`/`Entry` views, so a directory can no longer be asked
for a counter's place (it used to answer with an out-of-range slot), and the unused
`Index::complete`/`Completion` went. `build` returns `Result<void, BuildError>` with the descriptor
it refused, replacing the `refused()` state. `CounterSet` owns the index and the reader, built from
one `Layout`, so the pairing of a descriptor's index with a count's slot is made once; `Handler`
and the service program hold it. The text of the files has one home: `file_text.hpp` writes and
parses the counter file and the group file together, `GroupText::parse` checks a group file once and
`lines()` cannot fail; `text.hpp` was split into `path`, `completions` and `file_text`. The client
returns `Result<GroupText>` and `Result<Completions>` instead of filling parameters. Re-verified: all
191 host tests (`counters` 40, `handler` 15), `test_gen_ids.py` 20, `clang-tidy` and the comment
lints clean, both boots (rel 8/8 required, `counters_checks: passed (48 counters)`).
A review of that pass found five weak points, fixed in a third pass: `CounterSet` accepted a counter
of any tree (now `is_of` and a trap, tested by death tests) and could be copied (12 KB, views into
itself; both `Index` and `CounterSet` are now non-copyable, and `Index::clear()` replaces assigning
a fresh one); `Completions` held views of the caller's prefix (now `Completions::of` copies it and
refuses one longer than a name); the writers and `relative_name` returned a length with 0 for
failure (now `Option<string_view>`); `GroupText::lines()` filtered out the empty piece after the
last newline (now `take(count)` of the split, with `count()`). The fold became `Reader::fold`,
constexpr and checked by `static_assert`; `Index::Children` is a `std::ranges` view, so
`group.children() | views::transform(...)` composes; `MAX_NAME_BYTES` replaced the scattered 62.
A `split` view is not readable through a const object, so `lines()` is read where it is made.
Re-verified: all 191 host tests (`counters` 46, `handler` 15), `test_gen_ids.py` 20, `clang-tidy`
and the comment lints clean, both boots (rel 8/8 required, `counters_checks: passed (48 counters)`).
The handler no longer answers a counter asked as a group with a line of its own segment: it is
NotFile, and its test went.

The counter VMOs left `VmoDispatcher` (2026-12-19, the user's call: "还用D"). `create_counter_pages`
and `create_counter_names` had made the generic VMO class know `gktl::Counter` and the table layout;
they are now `counter_export::make_counts()` and `make_names()` in `//kernel/lib/counter_export`,
which return `Arc<mm::VmObject>` and know nothing of handles. userboot wraps each with
`VmoDispatcher::create()` and sets the rights from `COUNTERS_RIGHTS`, so the rights live where the
handles are made; `counter_vmo.cpp` is gone. Verified: `ktest sel=Counter.*:VmoRuns.*:VmaPhysical.*`
9 of 9, both boots (rel 8/8, `counters_checks: passed (48 counters)`), and a negative control that
gave `COUNTERS_RIGHTS` Write made `routing_checks` fail on the counter VMO write and map checks
(reverted). `VmoDispatcher::create_physical(runs, options)` and `VmoPhysicalOptions` were then
removed (the user's call, same day): only `vmo_runs_test` used them, and it now builds
`VmObjectPhysical` with `VmoFlags::Pinned` (and `Cached`) and wraps it with `VmoDispatcher::create()`.
`VmoRuns.RefusesWhatIsNotWholePages` became `RefusesWhatIsNotARun`: the object itself refuses an empty
list, an empty run, address 0 and a run past the top of memory (all InvArgs), and does not ask for
whole pages, which the dispatcher's overload had. `VmoDispatcher` is back to what it was before this
feature, apart from `create()`. Verified: `ktest sel=VmoRuns.*:Counter.*:VmaPhysical.*` 9 of 9 and
both boots again.

## Deviations from the design
`Index::build` builds in place and does not return the index by value, because the index is about
12 KB of fixed arrays (see the design). Otherwise none in the mechanism. The service's `read` renders the live value on each Read; a file read in
pieces by offset sees a value that can move between pieces.

## Found along the way
- `fsio::open` is one-way, so a refused open shows its status only on the first call on the new
  connection; `counters_checks` reads one byte to see it.
- The `clock_page` duplicate handle is not in init's "8 per component" count. Not investigated.
- `PATH_MAX` is a macro on macOS hosts, so the library's constant is `MAX_PATH_BYTES`.

## Not done
- `ktest all` was not run in full: `Counter.*` passed earlier, but the Hotplug tests hang with
  other people's uncommitted edits to `hotplug_test.cpp`, and nothing was re-run after the service
  work.
- `test_gen_ids.py` is not wired into any build or CI runner.
- The naming rule that unifies `port.observer.*` and `dispatcher.port.*`, and a shell command that
  reads the counters: not asked for.
- Graduating the design to `docs/design/`: not asked for.
