# Vocabulary

What this freestanding tree builds with: no exceptions (`-fno-exceptions`), no
RTTI (`-fno-rtti`), and its own library in place of much of `std::`. Look here
before writing a type or a helper that may already exist.

## Library layers

This repo has three library tiers, not one flat "the STL":

- **`ustl`** (`system/lib/ustl/`) — the freestanding STL replacement:
  containers, `Result`, `Option`, `Box`/`Rc`/`Arc`/`Weak`, `Dyn`, `Variant`,
  `BitFields`, intrusive collections, `ustl::mem::start_lifetime_as`,
  `ustl::SourceLocation`, algorithms. Usable from phys, host tools, and the
  kernel alike.

- **`ktl`** (`kernel/lib/ktl/`) — a thin kernel-space binding layer over `ustl`:
  fixes the allocator and fixes `ours::Status` as the `Result` error type, e.g.
  `ktl::Vec<T>` (`kernel/lib/ktl/include/ktl/vec.hpp:10`, `=
  ustl::collections::Vec<T, A>`), `ktl::Result<T>`. Exactly the elements
  `[0, size())` of a Vec exist, so its type needs no default constructor. What
  may run out of memory begins with `try_` and takes the allocation flags last:
  `vec.try_push_back(value, mm::ALLOC_ATOMIC)`.

- **`gktl`** ("Generic Kernel Tooling Library", `kernel/lib/gktl/`) — sits above
  both, for kernel-object utilities that aren't about storage/ownership:
  `gktl::Canary` (corruption detection), init-hooks, radix-tree, range types.

1. Freestanding-safe parts of `std::` are used directly throughout the kernel
   and are fine to reach for — `std::array`, `std::string_view`,
   `std::move`/`std::forward`, `std::construct_at`/`std::destroy_at`. Don't
   avoid these out of a blanket "never use std::" instinct; that instinct only
   applies to the allocating and exception-shaped parts.

1. Allocating or exception-shaped `std::` — `std::vector`, `std::string`,
   `std::unique_ptr`/`std::shared_ptr`, `std::expected`, `<iostream>`,
   `<filesystem>` — is host-toolchain-only. It shows up in
   `kernel/lib/obi/cli/*.cpp` and test binaries, never in true freestanding
   kernel/phys/arch code. Grep for existing usage in the target directory before
   assuming either way.

- Prefer freestanding-safe `std::` facilities (`std::atomic`,
  `std::memory_order`, `<type_traits>`, `<bit>`, `std::span`,
  `std::source_location`) over ustl wrappers. The exceptions are optional
  values (`ustl::Option`, which traps on empty access rather than UB) and
  `ustl::mem::start_lifetime_as` (`ustl/mem/lifetime.hpp`, because libc++ 23
  does not ship `std::start_lifetime_as` yet). For concurrent shared RAM,
  prefer `std::atomic` / `std::atomic_ref` over legacy `ktl::read_once` /
  `write_once` (see [concurrency-and-locking.md](concurrency-and-locking.md)).

## Errors

1. Return `ustl::Result<T, E>` (`system/lib/ustl/include/ustl/result.hpp`) from
   any operation that can fail — or its kernel alias `ktl::Result<T>` (`=
   ustl::Result<T, ours::Status>`, `kernel/lib/ktl/include/ktl/result.hpp:11`)
   when the error type is the standard kernel status. Construct
   successes/failures with the free functions `ustl::ok(value)` / `ustl::ok()` /
   `ustl::err(error)`, never by hand-building the type.

1. Propagate errors with manual early return — check `is_err()`, then `return
   x.unwrap_err();` (or fold the error into a different `Status` if the caller
   needs to add context). There is no `TRY`/`OURS_TRY` macro anywhere in this
   repo — don't invent one; follow the existing manual idiom, e.g.
   `kernel/phys/module_loader.cpp`.

1. `ours::Status` (`system/public/ours/status.hpp`) is the canonical kernel
   error enum. Reuse its existing members rather than inventing a parallel error
   type for a new subsystem, unless that subsystem genuinely needs richer error
   data than a status code carries.

1. Unrecoverable conditions call `panic(fmt, args...)` (`[[noreturn]]`,
   `system/public/ours/assert.hpp`; it formats in every environment, phys
   included), or `unreachable()` / `unimplement()`
   (`kernel/include/ours/panic.hpp`) — never a bare infinite loop or `abort()`.

## Ownership and allocation

1. Never reach for `std::unique_ptr`/`std::shared_ptr` in kernel code — they
   belong only in host-toolchain tools (`kernel/lib/obi/cli`, host tests),
   never under `kernel/`, `arch/`, `phys/`, or freestanding `system/lib/`.
   Use this tree's ownership vocabulary instead:
   - **raw pointer (`T *`)** — non-owning, borrowed access;
   - **`ustl::Box<T>`** (`system/lib/ustl/include/ustl/box.hpp`) — unique
     ownership of a single heap- or cache-allocated object (honors nested
     `T::Disposer` when adopted via `Box::adopt()` / `Box::from_raw()`);
   - **`ustl::Rc<T>`** (`system/lib/ustl/include/ustl/rc.hpp`) — single-domain
     (non-atomic) reference counting;
   - **`ustl::Arc<T>`** (`= ustl::Rc<T, ustl::sync::ThreadSafePolicy>`) —
     cross-CPU atomic reference counting;
   - **`ustl::Weak<T>`** — non-owning handle that does not keep the object
     alive.

   `ustl::RefCounted<T, Policy>` is the CRTP mixin that gives a type
   `retain()`/`release()` — e.g. `class VmAspace: public
   ustl::RefCounted<VmAspace, ustl::sync::ThreadSafePolicy>` with
   `ustl::Arc<VmArea> m_root_vma;`
   (`kernel/mm/include/ours/mm/vm_aspace.hpp:23,112`). Mixing threading
   policies is a compile error by design (`static_assert` in `Rc`) — never
   cast around it; pick the matching pointer type.

1. Raw heap allocation uses heap::kmalloc(size, Gaf[, NodeId]) and
   heap::kfree(ptr), declared in `kernel/lib/heap/include/heap/kmalloc.hpp`. The
   allocator is backed by MemCache/ObjectCache up to KMALLOC_MAX_CACHE_SIZE and
   by whole blocks of the page allocator up to KMALLOC_MAX_SIZE, and takes no
   sleeping lock at either size. `new` and heap::allocate_raw() (storage with an
   alignment, for containers) are the same heap; above KMALLOC_MAX_SIZE they
   answer null. A large buffer that need not be physically contiguous is asked
   for by name, heap::vmalloc(), which may sleep and returns an owning VmBuffer.
   Keep allocation requirements explicit through Gaf: ALLOC_ATOMIC where the
   caller cannot block.

1. Placement-new with an allocation-flag argument is the kernel object-
   allocation idiom: `new (alloc_flags) T(...)` or `new (alloc_flags) T[n]()`.
   Declarations are in `kernel/lib/heap/include/heap/new.hpp` and implementation
   in `kernel/lib/heap/src/new.cpp`. Select implemented flags from
   `kernel/mm/include/ours/mm/alloc_flags.hpp`. A container takes raw storage
   instead, from `heap::allocate_raw()` through `ktl::Allocator`. CanWait
   belongs to the PMM Result/ShouldWait protocol, not a heap-pointer return.
   CanBlock describes the caller context and does not enable direct reclaim.

1. Intrusive lists use `ustl::collections::intrusive::List` plus the
   `USTL_DECLARE_HOOK_OPTION`/`USTL_DECLARE_LIST` macros to wire up a member
   hook (`system/lib/ustl/include/ustl/collections/intrusive/list.hpp`; real
   usage in `kernel/mm/include/ours/mm/vm_aspace.hpp:117-119`). These macros are
   a sanctioned exception to the macro rules in `conventions.md` — they generate
   boilerplate no template alone expresses this tersely here.

## Locks and paired state

1. Every lock type is annotated with a clang thread-safety capability at its
   declaration: `class TA_CAPABILITY("Mutex") Mutex { ... }` (pattern from
   `kernel/include/ours/sync/mutex.hpp:16`,
   `kernel/include/ours/sync/spin_lock.hpp:37`). Any new lock type must do the
   same.

1. Guarded members are annotated `TA_GUARDED(lock)` at the point of declaration,
   never left implicit — e.g. `static Timers TIMERS TA_GUARDED(LOCK);`
   (`kernel/lib/sampler/include/sampler/session.hpp:205`). Functions that
   require a lock held on entry declare `TA_REQUIRES(lock())`
   (`kernel/include/ours/task/scheduler.hpp`).

1. The only spellings are `TA_CAPABILITY`/`TA_GUARDED`/`TA_REQUIRES`
   (`system/public/ours/compiler.hpp`). The short forms
   `TA_CAP`/`TA_GUARD`/`TA_REQUIRE` were compatibility macros for pre-refactor
   headers; their last uses were converted and the macros deleted, so they no
   longer compile.

1. Take locks through `lockdep::Guard`/`lockdep::ScopedGuard` (re-exported at
   `kernel/include/ours/lockdep.hpp:8-14`), not by calling `lock()`/`unlock()`
   directly. That's what feeds `system/lib/lockdep`'s cycle detection — a lock
   taken outside a Guard is invisible to lockdep.

1. Every lock is taken with that one `Guard`. Do not write a guard class of a
   module's own, nor an alias that hides the option (the user's rule of
   2027-01-01): a change to the interface then has one place to be made, and
   the site says what it does. A step that goes with the lock is a call after
   it, as `Scheduler::update_runtime()` is. An exception needs a reason that
   `Guard` cannot meet, and the user's agreement; `ChainGuard`, whose lock may
   be refused, has one.

1. `sync::BasicLockPolicy<Lock, Option>` is the ready-made policy of a lock that
   is only acquired and released. It is optional: a lock with a state or steps
   of its own writes its own policy, as `ChainLock` does, and can still save the
   CPU's state with `sync::CpuState<Option>`.

1. The same goes for every paired state change, not only locks: a stretch with
   interrupts on or off, or preemption off, is a scope with an RAII object --
   `arch::AutoInterruptEnabler`, `arch::AutoInterruptDisabler`,
   `task::AutoPreemptDisabler` -- never a manual call and its matching undo,
   which an early return or a later edit can separate (the user's call,
   2026-10-04). A path that changes the state and never comes back, such as a
   thread exiting or the idle loop, has no scope to give back; it makes the one
   call and says why in a comment.

## Assertions

1. Invariants that must hold in every build: `ASSERT(condition, "message",
   args...)` (`system/public/ours/assert.hpp`) — always panics via `ours::panic`
   on failure, never compiled out.

1. Invariants that are expensive or only meaningful for debugging:
   `DEBUG_ASSERT(condition, ...)` — compiles to nothing unless `DEBUG` is
   defined. Use `DEBUG_ASSERT` for checks with real runtime cost (e.g. an O(n)
   list-consistency walk); use `ASSERT` for cheap checks that should hold in
   production too.

1. There is no `CHECK`/`DCHECK` anywhere in this repo — don't introduce
   Google-style names; the project's macros are the unprefixed
   `ASSERT`/`DEBUG_ASSERT`.

1. For objects prone to use-after-free or heap corruption, embed a `gktl::Canary
   m_canary` seeded with the object's type (`gktl::Canary m_canary{this};`, or
   `gktl::magic<Derived>()` from a base's constructor, as `SoloDispatcher` and
   `PeeredDispatcher` do) and check it on entry with `m_canary.verify<Self>()` —
   the repo's convention for catching corruption early on hot kernel objects,
   e.g. `VmMapping` and every dispatcher
   (`kernel/lib/gktl/include/gktl/canary.hpp`). Write that call itself: no
   wrapper such as `verify_canary()` (the user's rule, 2026-10-25), so every
   check names the type it compares against, and a canary seeded with a short
   name (`gktl::magic("PortDispatcher")`) is never paired with `verify<Self>()`,
   which hashes the qualified one.

## Module boundaries

A module is implemented in C++ and exposes only a C API and a C ABI, so a change
to a C++ type inside it does not change a caller's binary. This is the user's
rule of 2026-11-15, taken from Fuchsia's "C++ in Zircon", section "Hermetic
C++": <https://fuchsia.dev/fuchsia-src/development/languages/c-cpp/cxx>

The outside of the module is C functions, C types, and the C calling convention.
C calls them directly, C++ calls them directly, and another language calls them
through its foreign-function interface. Inside, classes, templates, and other
C++ are free. A C++ library may be linked in statically. Its layout, its mangled
names, and its calling convention must not appear in the module's public ABI.

In this tree that means:

- The syscall surface and the vDSO stubs are C. A call does not pass a C++
  object, a reference, or a mangled symbol.

- Assembly enters the C++ only through `extern "C"` functions. Parameters and
  results are C types, or a standard-layout record of integers whose offsets are
  pinned with `static_assert`. The assembly names those offsets, not the C++
  type.

- A vtable, a template, or an exception does not cross that boundary. The build
  already passes `-fno-exceptions` and `-fno-rtti`.

`hermetic_source_set()` is a different mechanism. It localizes symbols and
checks undefined references. Using it does not by itself make an API a C API. A
module is hermetic C++ when the symbols it exports are C.

- A module's exported entry is `extern "C"` with C types. C++ stays behind that
  entry (hermetic C++, the user's rule, 2026-11-15).

## Settled mechanisms

- Device-driver families dispatch through a `constexpr` ops table, never
  `virtual`: the user rejects virtual dispatch there on instruction-cache
  grounds.

- In ustl's intrusive node algorithms, a policy or observer (tree augmentation,
  for example) is a struct of function pointers passed as a parameter to the
  operations that need it, never a class template parameter and never a
  per-policy template, so the shared algorithm is emitted once. Each such
  operation comes in a policy-taking and a plain variant.

- Architecture selection is done by which headers GN compiles, never by
  dispatch: `VmAspace` holds a plain `ArchVmAspace m_arch;`, only the active
  arch's `<ours/mm/arch_vm_aspace.hpp>` exists on the include path, and
  `vm_aspace.hpp` `#error`s without it. No CRTP and no virtual base is needed.
- Compiler runtime symbols the compiler emits (`__udivti3`, soft-float helpers,
  wide atomics) come from the toolchain's own library, `libclang_rt.builtins`
  under LLVM or `libgcc` under GCC. Never hand-write them.

1. C++26 reflection (`std::meta`) is not in the compiler this tree builds with
   ([cpp26.md](cpp26.md)), so it is *not* an alternative to macros here yet,
   despite what "annotations after c++26" might suggest.
   `kernel/lib/gktl/include/gktl/dyn.hpp` and `gktl/experiment.hpp` are
   explicitly-named exploratory sketches — one doesn't even compile as written —
   and nothing else in the repo includes either file. Don't build new features
   on top of them, and don't present them to the user as a supported pattern; if
   a task genuinely seems to call for that direction, ask the user first rather
   than extending the sketch unprompted.

1. **A callback that takes a plain function is no reason for global state.**
   `Thread::spawn()` takes `auto (*)(void *) -> i32`, and `GKTL_INIT_HOOK` a
   bare function; neither forces the state that function works on out of an
   object. A lambda that captures nothing converts to the function pointer,
   takes the object as its `void *` and calls a member:

   ```cpp
   task::Thread::spawn(
       "memory-watchdog",
       [](void *const self) -> i32 { return static_cast<Self *>(self)->run(); },
       this, task::DEFAULT_PRIORITY);
   ```

   Only the entry point is free; the lock, the event and the data stay members,
   where `TA_GUARDED` lets `-Wthread-safety` check every access. The memory
   watchdog was first written as a class of statics over globals in an anonymous
   namespace, so its lock guarded nothing the analysis could see, and the PMM's
   gate as free functions over six globals that must change together
   (`7a9facd7`, `e01f8c42`; the user's review, 2026-10-29).
