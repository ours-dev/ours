---
name: modern-cpp-development
description: Style rules and this repo's actual C++26 kernel conventions — object orientation (encapsulation, one owner per invariant, composition not inheritance), error handling (ustl::Result/ours::Status), ownership (Box/Rc/Arc/Weak, no unique_ptr), advanced static polymorphism (CRTP, deducing this, hidden friends, type erasure), memory/ABI safety (implicit lifetime, trivial_abi, lifetimebound), locking annotations, concurrency, namespacing, build-time polymorphism, and hermetic C++ (C ABI outside, C++ inside). Use when writing, changing or refactoring any C++ in this repo, when shaping a C++ interface or type (what a fallible function returns, who owns an object, span, Option, concept or virtual), and when asked how this repo writes something or to turn C-like code into modern C++ ("按现代 C++ 改", "接口该返回什么类型", "太像 C 了").
---

# Modern C++ Development

This is a freestanding microkernel built as C++26 (`ours_cxx_version` in
`build/config/cxx_version.gni`), with no exceptions and no RTTI. C++ is used
here to have the compiler hold what a C kernel holds in comments and review.
The six principles below are how to decide that. They matter more than any
single feature: reaching for `concept`, CRTP, or `span` without one of these
reasons is decoration.

Before writing, read what applies:

- [references/comments.md](references/comments.md) -- the fixed shape of a
  function comment and what a body may say. Read before writing any comment.
- [references/conventions.md](references/conventions.md) -- naming,
  declarations, enums, classes, namespaces, headers, macros, and the C-like
  shapes to replace.
- [references/vocabulary.md](references/vocabulary.md) -- which library type
  already does it: errors, ownership (`Box`/`Rc`/`Arc`/`Weak`), allocation,
  locks, assertions, module boundaries, and mechanisms already settled.
- [references/cpp26.md](references/cpp26.md) -- what this compiler accepts and
  lacks (verified by `scripts/probe_cpp26.py`), which C++20 to C++26 form
  replaces each older technique, deducing `this` vs CRTP, and P0848
  conditionally trivial special members. Read before writing a template or
  doing a modernising refactor.
- [references/techniques.md](references/techniques.md) -- an index from the
  question a design raises ("only Y may call this", "b() only after a()", "zero
  allocation type erasure", "CRTP vs mixin") to the technique that answers it,
  including advanced static polymorphism and compile-time patterns, when each
  fits and when it does not. Read while shaping any interface or type.
- [references/memory-abi-and-safety.md](references/memory-abi-and-safety.md) --
  freestanding object lifetime (`start_lifetime_as`, implicit-lifetime types,
  `std::launder`, `[[no_unique_address]]` tail-padding rules), freestanding
  runtime landmines, ABI and register passing (`[[clang::trivial_abi]]`, P0848,
  `[[clang::musttail]]`), and Clang's static safety toolchain
  (`lifetimebound`, `lifetime_capture_by_this`, `noescape`, `reinitializes`,
  `gsl::Owner`/`Pointer`, `-Wlifetime-safety`).
- [references/concurrency-and-locking.md](references/concurrency-and-locking.md)
  -- `volatile` vs `std::atomic`/`atomic_ref`, memory ordering and fences, SMP
  false-sharing alignment, packed atomics and ABA tags, and the Clang
  `-Wthread-safety` playbook and blind spots.
- [references/combinations.md](references/combinations.md) -- whole examples of
  techniques used together: a checked system call edge, a borrowed lookup, a
  one-way transfer, a transaction, a driver family, a complete table, a thin
  walk with `FunctionRef`, a register block, an implicit-lifetime DMA boundary,
  a register-returned handle, and a `musttail` dispatch loop.

The code outside this skill is the ground truth. Where the two disagree, fix
the skill.

## 1. Make the wrong use fail to compile

For each interface, ask what a caller can still get wrong, and whether a type
can take that away. A rule in a comment is checked by whoever remembers it.

- `ustl::function::Function` holds its target in a fixed inline buffer. A
  capture that outgrows it stops compiling on that line, so code holding a spin
  lock cannot reach the heap by accident.
- `ustl::Rc` asserts that the pointee's threading policy matches the pointer's:
  an object shared across CPUs cannot be held by a single-threaded count.
- `user_copy::CopyAllowed` demands unique object representations. A struct with
  a padding hole cannot be copied to user space, where the hole would carry
  kernel stack bytes out.
- `irq::Domain::find_line()` takes an `IrqRcuReadGuard const &` it never reads.
  The call cannot be written without the protection it needs.

A primitive with rules (a CPU number that may be invalid, a page-aligned
offset) is the same case: give it a type that enforces them.

Do this as a step, not as a hope. Write the rules of the interface down first,
every "must", "only", "after" and "never", and look each one up in
[techniques.md](references/techniques.md). A rule that ends as an `ASSERT` or a
comment carries the reason the compiler cannot hold it.

## 2. One owner per invariant

A type owns its data and what must stay true of it, and offers verbs rather
than fields. A `struct` whose fields are written by whoever holds it has moved
its invariant into every call site.

- If two places can each answer "what is this thing's X", they will one day
  disagree: a page fault once resolved against one address space while CR3 was
  loaded from another. Keep one owner and have the other ask.
- Behaviour lives with its type. A function that reads or judges a type's
  objects is a member; one that concerns the type but needs no object is a
  static member (`ResourceDispatcher::space_of()`). Free functions beside a
  class are the C shape of a method.
- `PreemptionState` keeps its packed counter private and offers
  `disable_preemption()` and `enable_preemption()`.
- The constructor establishes the invariant. Zero-filled per-CPU storage is not
  a constructed object: an intrusive list in it has null links, not an empty
  ring. A per-CPU object is a `CPU_LOCAL_OBJECT`, constructed in place on every
  CPU, as `Scheduler::PER_CPU` is.
- Keep the lock beside the data, as members with `TA_GUARDED`. The analysis
  cannot check state it cannot tie to a lock, which is what globals and
  `static` members of a stateless class give it.

## 3. What must be undone is a scope

Lock and unlock, disable and enable, take and give back: write the pair as an
object whose destructor does the second half (`lockdep::Guard`,
`task::AutoPreemptDisabler`, `arch::AutoInterruptDisabler`). An early return
added next year cannot then separate them.

Where several callers follow the same protocol, one function runs it and takes
their work as a callable. `irq::with_line()` takes the read guard, looks the
line up, maps the failure and calls the operation; no caller repeats the
lifetime rule, so none can get it wrong.

## 4. The signature says how it can fail

A value that may be absent is `ustl::Option<T>`; an operation that may fail
with a value is `ktl::Result<T>`. A `Status` beside an out-parameter lets the
caller read the parameter after a failure; the return type does not.

Both are returned through memory today because their special members are
unconditionally user-provided (`docs/repairs/261003/ustl.md`). Fix that in
`ustl` with P0848 conditionally trivial special members (and
`[[clang::trivial_abi]]` for non-trivial handles) rather than regressing
signatures to out-parameters; see
[memory-abi-and-safety.md](references/memory-abi-and-safety.md).

## 5. Choose dispatch by when the choice is known

| The choice is made            | Use                  | Model                |
|-------------------------------|----------------------|----------------------|
| by the build                  | a plain member       | `VmAspace::m_arch`   |
| by the instantiation          | template + `concept` | `TableDeposits`      |
| at run time, from a fixed set | `switch`, a type list | `DispatcherRegistry` |
| at run time, from an open set | `virtual`            | `mm::PageProvider`   |

- Where the types in a fixed set share an interface, `ustl::Dyn` erases them
  without a base class (`loop::Source`). For a single synchronous callback, a
  non-owning `FunctionRef` avoids both allocation and `Function`'s capture
  limit.
- CRTP injects behaviour, static members, and hidden-friend operators into
  unrelated types with no vtable (`ustl::RefCounted`), where `this auto &&self`
  cannot ([cpp26.md](references/cpp26.md)).
- `virtual` is rare here. Ask the developer before introducing any base class,
  with the composition alternative spelled out (the user's standing rule).
- Two places are already decided the other way: device-driver families use a
  `constexpr` ops table, and ustl's intrusive-node policies are structs of
  function pointers so the algorithm is emitted once. Both are about code size
  and cache, and apply only there.
- Do not build an abstraction for a second user that does not exist.

## 6. Check what the compiler made of it

"Zero-cost" is a claim about one compiler on one target, so look before relying
on it where it matters. Compile a `[[gnu::noinline]]` probe with the kernel's
flags and read it with `prebuilt/clang/llvm-23/bin/llvm-objdump`: that is how
`Result` was found to take a hidden pointer. `./ours perf code-size` sizes what
an operation runs through, and `./ours perf step-count` counts its instructions.
Bring numbers to the user before trading clarity for speed.

## Finishing

These principles cover code you are writing. Reshaping an existing interface
changes its callers, so propose it rather than folding it into another change.
Then run the `cpp-write-and-verify` skill.

Add a correction to the matching reference the second time it has to be made.
