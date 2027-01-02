# Conventions

How code is written in this tree. These are the project's choices, not general
C++ advice; read the section for what you are about to write. `.clang-format`
and `.clang-tidy` enforce layout, identifier case, braces, trailing return types
(except on `void` functions), `using` over `typedef`, `enum class`, nested
ternaries and `#pragma once`.

## Naming

1. Follow Rust naming conventions as the default for project interfaces (user
   decision, 2026-11-04). Use short `UpperCamelCase` nouns for core types and
   enum variants (`Channel`, `Vma`, `Mount`) and `snake_case` for methods
   (`as_`/`into_`/`to_` conversions, `is_` predicates, `new` or the type's own
   name for factories). Treat Zircon as a secondary reference where semantics
   match, and preserve established local spellings (`with_source()`, `Vma`
   rather than `Vmar`).
   - Hardware and firmware nouns (`pin`, `line`, `GSI`, `INTID`, `NSID`) come
     from their specs, not application-architecture suffixes (`DescTable` is
     not a `Store`).
   - Wire-protocol names keep the platform family prefix (`ours.block.Block`)
     regardless of C++ namespace; C ABI vDSO symbols stay `ours_<name>`.
   - **The delete test:** a helper abstraction earns its name only if deleting
     it would force callers to duplicate an invariant or check.

1. Naming first. When a change could improve naming, types, or interfaces, do
   the naming. A wrong name misleads every future reader and costs nothing to
   correct, whereas an awkward interface at least describes itself honestly.
   Treat a stale or inaccurate name as a defect rather than a cosmetic issue: a
   `ClockSource *` called `CLKEVT`, an `m_priority` that is really a rating, a
   misspelled `entroll`. Naming corrections belong early in a multi-step repair,
   not in a tidy-up pass at the end that gets dropped for being cosmetic.

1. Variables with static storage are `SCREAMING_SNAKE_CASE`, with no `g_` or
   `s_` prefix (the user's rule, 2026-10-06; `.clang-tidy`'s
   `GlobalVariableCase`, `StaticVariableCase` and `ClassMemberCase`). That is
   every variable that outlives a call and is shared by every caller: one at
   namespace scope, in an anonymous namespace, `thread_local` or `extern "C"`; a
   `static` local; a `static` data member -- mutable or not. The case marks
   shared state at each use, where a lower-case name reads like a local; a
   prefix on top of the case would say it twice. A member of each object keeps
   `m_` and lower case.

- New constants and variables with static storage are `SCREAMING_SNAKE_CASE`, as
  the checked-in `.clang-tidy` requires. Legacy `kCamelCase` constants and `g_`
  globals are not a template to copy. One exception: the options a `Guard` is
  written with (`IrqSave`, `NoIrqSave`) are values named like the enumerators
  they stand for. Pass one as an argument, `Guard guard{lock, IrqSave}`; the
  type, for a `lockdep_policy` overload, is `lockdep::OptionTag<IrqSave>`.

- A bitmask of caller-supplied flags is named `*Options` (`UnmapOptions`,
  `EnqueueOptions`) and its parameter `options`; never `*Control`.

- Source and header file names separate words with underscores, never hyphens.

## Comments

Read [comments.md](comments.md) before writing or changing one: the shape of a
function comment, the four kinds of comment in a body, and the scripts that
check them.

## Declarations

1. Const-first principle: In all contexts, every definition of a variable,
   function, function parameter, or template parameter should be qualified with
   one of __const__, __constexpr__, __constinit__, or __consteval__, unless the
   object needs to be mutable. Each of the three has one job and they are not
   interchangeable — see "Constants and configuration" for which to reach for.

1. Constants and configuration — `constexpr` defines constants, a macro only
   carries a build-time value inward, and `const` merely marks something
   read-only:

    - **`constexpr` defines every named constant.** Never a `#define`. A macro
      constant has no type, no scope and no namespace: it takes part in whatever
      arithmetic it lands in without a word of complaint, and it claims its name
      in every translation unit that transitively includes the header. `HZ` was
      the cautionary case — a bare two-letter `#define` written *above* the
      includes in `kernel/include/ours/time/cfg.hpp`, so every header pulled in
      afterwards saw it occupying the global namespace. Typed as `constexpr auto
      HZ = static_cast<Duration::rep>(OURS_CONFIG_HZ)` in `ours::time`, it also
      stopped being able to change the deduced type of the duration computed
      from it (`Nanoseconds / u64` deduces the common type of `int64_t` and
      `uint64_t`, which is `uint64_t`).
    - **Macros carry build configuration in, and nothing else.** A value the
      build system must set from the command line — `OURS_CONFIG_HZ`,
      `MP_MAX_CPUS`, `KERNEL_DEBUG_LEVEL` — has to be a macro, because there is
      no other channel into the translation unit. Consume it exactly once, at
      the point of definition, into a `constexpr` of the right type; the rest of
      the code sees only that.
    - **`const` expresses read-only, not compile-time.** It promises this object
      will not be written through here. Reach for `constexpr` when the value is
      known at compile time and `const` when it is not.
    - **Never spell `constexpr` and `const` on the same declaration.**
      `constexpr static auto const PIT_MODE = 0x43;` is legal — the `const` is
      merely redundant there — but the two keywords carry different meanings in
      this codebase, and putting both on one object says the author could not
      decide which one they meant. `constexpr` already implies const, so write
      `constexpr static auto PIT_MODE = 0x43;`. This is about the declared
      object only: a `const` that belongs to a pointee (`static constexpr char
      const *SECTION`), to a parameter (`constexpr auto align_up(usize const
      value)`), or to a member function's implicit object (`constexpr auto
      when() const -> TimePoint<>`) qualifies a different entity and stays.

1. Always use trailing return types for all function signatures, even for
   functions which return void. This is universal in the real codebase: `auto
   init() -> Status;`, `auto bootmem_allocate(...) -> bootmem::Range`.

1. Use the ternary operator (`? :`) only to initialize a `const` or `constexpr`
   variable, and never nest it (the user's call, 2026-12-21). There it is what
   lets the value stay constant: an `if`-`else` would force a mutable variable
   assigned later, against the const-first rule. Everywhere else -- assignments,
   arguments, return expressions -- write `if`-`else`, which reads better and
   gives each branch its own breakpoint.

1. Discard a `[[nodiscard]]` result on purpose with C++26's placeholder
   variable, `auto _ = f(...);`, and say why in a comment beside it -- not
   `static_cast<void>(...)` or `(void)` (the user's call, 2026-10-03).
   `[[maybe_unused]]` cannot do this: it applies to a declaration, never to an
   expression. When an assertion checks the value, name it instead:
   `[[maybe_unused]] auto const status = f(); DEBUG_ASSERT(Status::Ok ==
   status);` -- a release build drops the assertion, so the name would otherwise
   be unused. `auto _` keeps the result alive to the end of the enclosing block,
   where the cast destroyed it at the end of the statement: nothing changes for
   a trivially destructible result (a `Status`, an enum, an integer, an
   iterator), but for one that owns something (a `Box`, an `Arc`, a guard) check
   that the later destruction changes nothing, or keep the cast and say why.
   Under a `case` label with another after it, brace the case: a declaration
   cannot be jumped over. C++26 permits multiple `auto _` declarations in the
   same block without colliding names.

1. Using `[[nodiscard]]` attribute for functions that return a value that should
   not be ignored — `ustl::Result` itself is declared `[[nodiscard]]` at the
   class level (`system/lib/ustl/include/ustl/result.hpp:43`); do the same for
   any function returning a `Result`/`Status`-like value, not just the type
   definition.

- Attribute macros (`INIT_CODE`, `FORCE_INLINE`) go on their own line above the
  declaration; `PACKED` is the one exception and stays inline with the type. An
  attribute macro expands to the attribute only: never fold `inline` into one,
  write `inline` where the language needs it.

- Use the prelude integer aliases (`u8` ... `usize`,
  `kernel/include/ours/prelude.hpp`) instead of `std::size_t` or
  `std::uint32_t`.

1. Use `using` aliases with ustl's collection vocabulary (`Element`, `Size`,
   `Iter`/`IterMut`, `Ref`/`RefMut`, `Ptr`/`PtrMut`), not the legacy STL names
   (`value_type`, `iterator`). The one exception is an adapter that must satisfy
   the standard `Allocator` requirement, see
   `kernel/lib/ktl/include/ktl/allocator.hpp`.

- Let the compiler deduce a template's arguments where it can:
  `Guard guard{lock, IrqSave}`, not
  `Guard<sync::SpinLock, IrqSave> guard{lock}`. Write them out where deduction
  is easily ambiguous or picks another type than the one meant. A preference,
  not a requirement (the user's call of 2027-01-01): a declaration with nothing
  to deduce from, such as a member or an alias, names its type.

- A helper that one `.cpp` alone uses is a function in that file's anonymous
  namespace. Do not declare it in the header, not even as a `private` member
  (the user's rule of 2027-01-01): every reader of the class then meets a step
  of its implementation.

## Enums and flags

1. Enum variants are `CamelCase` (`Status::Ok`).

1. When documenting an enum, put each variant's explanation directly above that
   variant and leave a blank line between variants (user decision, 2026-11-04).
   Keep any type-level comment focused on the shared contract.

1. **`std::to_underlying` converts an enumerator, never
   `static_cast<Underlying>`** (the user's rule, 2026-10-28). The cast names a
   type the enum already knows, so it keeps compiling after the enum's base
   changes and quietly converts to the wrong width or signedness;
   `std::to_underlying(x)` cannot be wrong about it. `<utility>` is where it
   comes from.

   This only reads well if the enum has an unsigned base, so **give every `enum
   class` used as an index or a bit count an explicit one** -- `: u32` keeps the
   width the implicit `int` had, so no layout changes. Without a base the
   underlying type is `int`, and then `-Wconversion`
   (`build/config/BUILD.gn:185`) objects to indexing an array with it and
   `std::bit_width` refuses it outright, which is what brings the cast back:
   `static_cast<usize>(std::to_underlying(x))` is the worst of both and was what
   `page_queues.hpp` had. Fix the enum, not the call site.

1. Prefer a `Flags` word (an `enum class` with `USTL_ENABLE_ENUM_BITMASK`,
   tested and set with bit operations) over separate `bool` members or variables
   wherever state is a set of yes/no facts about one object (the user's rule,
   2026-10-03): `VmasFlags::Destroyed` rather than `bool m_destroyed`. One
   condition comes with it, because two `bool`s are two memory locations and one
   word is one: every bit in a word must be written under the same protection --
   the same lock, or atomic read-modify- writes (`fetch_or`, `fetch_and`) on an
   atomic word. A bit set under one lock and another set without it, or under
   another lock, makes each write's read-modify-write erase the other's. A fact
   guarded differently from the rest gets a word, or an atomic, of its own.

   Which yes/no facts it covers (the user's rule, 2026-10-07):
   - **A state the object is in** -- shut down, destroyed, attached, held --
     goes in the class's Flags word even when it is the only one: the word is
     where the next such fact will go, and it reads as state, not as a stray
     answer.
   - **A fact the object already holds another way** is derived, not stored:
     `VmoDispatcher::is_vdso()` reads whether its vDSO code segment is empty,
     rather than keeping a `bool` that could disagree with it.
   - **An outcome stays a `bool`**: a function's result, a parameter, a local,
     and the `bool` of an RAII scope object that says whether it still holds
     what it took.
   - **Public fields of plain structs are out of scope**: a record its readers
     fill and read field by field (designated initialisers, a fixed handoff
     layout) keeps its `bool` fields.

## Classes

1. **What concerns a type is its member** (the user's rule, 2026-12-21). A
   function that reads or judges a type's objects is a member function; one
   about the type that needs no object is a static member, private when only the
   class calls it. A free function is for what belongs to no type. Ask which
   type it belongs to, not whether there is state to guard: `space_of(kind)` has
   none and is still `ResourceDispatcher`'s. A question about another module's
   data belongs to that module (`platform::touches_kernel_ioports()`).

1. **A step that one function takes is a lambda in that function, not a
   member** (the user's rule, 2026-12-25). It gets a member of its own when
   more than one caller needs it, or when the caller cannot do it itself for
   lack of access to what it writes.

1. Encapsulate implementation details in a private nested type rather than
   leaking storage/bookkeeping into the public interface. Prefer a private
   nested `struct`/`class` (or a `detail`/`priv` sub-namespace for free
   functions — see "Namespaces") over exposing raw fields or helper
   functions that only the class itself should call.

1. **"OOP" here does not mean inheritance, and inheritance is not yours to
   choose.** Composition is the default and needs no discussion: reuse comes
   from holding a member and forwarding through it (principle 5 of the skill).
   `VmAspace` *composes* `ArchVmAspace m_arch` rather than
   deriving from it.

   A base class *is* allowed — but **ask the developer before introducing one**,
   every time, even where it looks obviously right. This is a standing
   instruction, not a stylistic preference: put the question with the
   composition alternative spelled out, and let them decide. Do not quietly add
   a base class, and do not contort a design into an awkward composition to
   avoid asking.

   The two shapes that have already been decided, and so do not need asking
   again: a genuinely open, runtime-selected hierarchy (the kernel-object
   `Dispatcher` family, chosen by a syscall argument), and CRTP injecting
   behaviour with no vtable (`ustl::RefCounted<Self, Policy>`). If a base class
   would exist only so two types can share a function body, that is the case
   where a member is the answer — but say so and confirm rather than assuming.

1. **Nor does it mean a class per concept.** A "manager" holding no state and a
   class whose methods never touch `this` are namespaces wearing a costume —
   write a namespace, or free functions in a `detail`/`priv` sub-namespace. The
   test is whether there is an invariant to guard.

1. **Padding is written out, never left to the compiler** (the user's rule,
   2027-01-01). A gap with a name shows where the next field fits; an implicit
   one is found only by measuring. When you add, remove or reorder the members
   of a class:
   - Order them first: what is used together stays together, and small members
     fill each other's gaps as far as that allows.
   - Write each gap that is left, the tail included, as integers of their
     natural alignment: `[[maybe_unused]] u16 m_padding0{};`, and `u8`, `u16`,
     `u32` for seven bytes, not one byte array. The next field takes one over
     by renaming it, and no offset moves.
   - Put the class between `#pragma clang diagnostic push`,
     `#pragma clang diagnostic error "-Wpadded"` and `#pragma clang diagnostic
     pop`, so a gap that comes back stops the build. `-Wpadded` judges only the
     types written between them: a member's own type needs its own.
   - Build with `lockdep_enable=true` as well if the class holds a lock or a
     `lockdep::LockContext`, which have another size there.

   `Thread` and the types it is made of are the model
   (`kernel/include/ours/task/thread.hpp`). A class whose members you do not
   touch is not converted in passing, and a template whose gaps depend on its
   parameter, such as `ustl::Option<T>`, cannot name them.

- A name that adds nothing to a type is an alias, not an empty derived class:
  `using CurrentMailbox = mm::CpuLocal::Current<Mailbox>;`, never `class
  CurrentMailbox: public mm::CpuLocal::Current<Mailbox> {};`. Derive only to add
  members, as `Scheduler::Current` does.

## Namespaces

1. Root namespace is `ours::`, with one nested namespace per subsystem:
   `ours::mm`, `ours::object`, `ours::sync`, `ours::task`, `ours::phys`,
   `ours::time`, `ours::irq`. Put new subsystem code in `ours::<subsystem>`.

1. Architecture-specific code lives in its own top-level `arch::`/`arch::paging`
   namespace, not nested under `ours::`. Architecture selection happens at the
   GN/build-toolchain level (which arch directory's headers get compiled), not
   through namespace-based runtime dispatch — see principle 5 of the skill.

1. Library code (`ustl`, `ktl`, `gktl`, `lockdep`, `obi`) stays in its own flat
   namespace matching its directory. Don't nest a library's namespace under
   `ours::`.

1. Wrap translation-unit-local helpers in an unnamed `namespace { ... }` block
   rather than marking them `static` — this is pervasive in the codebase (100+
   occurrences under `kernel/`), e.g. `kernel/phys/module_loader.cpp:16-37`.
   Genuinely internal-but-cross-TU code goes in a nested `priv` or `detail`
   sub-namespace instead (e.g. `kernel/include/ours/sync/rwlock.hpp`,
   `kernel/mm/include/ours/mm/pmm.hpp`).
   This is for helpers that belong to no type; a helper of a class is its
   private static member (see "Classes").

## Headers

1. Use `.hpp` for all new C++ headers. `.h` is reserved for the freestanding
   libc shim (`system/lib/libc/include/*.h`) — never give a new C++ header a
   `.h` extension.

1. Use classic include guards, not `#pragma once`, for new headers:
   `OURS_<PATH>_HPP` / `USTL_<PATH>_HPP` / `KTL_<PATH>_HPP` / `GKTL_<PATH>_HPP`,
   matching the header's path — e.g. `OURS_MM_VM_ASPACE_HPP` for
   `ours/mm/vm_aspace.hpp`. A minority of existing `gktl`/`arch` headers use
   `#pragma once`; that's pre-existing inconsistency, not a precedent — don't
   add to it.

## Macros

1. Decline macros for anything expressing *logic* — prefer inline functions,
   `constexpr` functions, or templates instead. Macros are a powerful but
   dangerous feature: they're hard to read, hard to debug, and easy to misuse.

1. Decline macros for *constants* too. `constexpr` defines constants; a macro's
   only sanctioned role as a value is carrying a build-time setting inward, and
   that setting should be consumed into a typed `constexpr` at its point of
   definition. See "Constants and configuration" under Declarations for the
   full rule and the `HZ` example.

1. Macros remain the sanctioned tool for cross-cutting declarative annotations
   C++ has no other syntax for: invariants (`ASSERT`/`DEBUG_ASSERT`),
   thread-safety capabilities (`TA_*`), and intrusive-container hook boilerplate
   (`USTL_DECLARE_LIST`/`USTL_DECLARE_HOOK_OPTION`). Reuse the existing ones —
   don't write a parallel macro that does the same job under a different name.

1. One more pair of macros is sanctioned, the user's call of 2026-11-03:
   `USTL_DYN_MEMBER` and `USTL_DYN_MEMBER_OR` (`ustl/dyn.hpp`) declare the
   dispatch of one method of a `ustl::Dyn` interface, because naming a member is
   the one thing a template cannot do. They declare a struct and nothing else; a
   dispatch with logic of its own is a hand-written struct with a static call
   operator.

- Never wrap something the language already spells in a macro; attribute macros
  exist only for vendor attributes (`[[gnu::...]]`, `[[msvc::...]]`).

## C-like shapes

Much of the tree still has these. New code does not copy them. For older C++
idioms replaced by C++20 to C++26 features, see
[cpp26.md](cpp26.md#the-replacements).

| About to write                        | Write                          |
|---------------------------------------|--------------------------------|
| `Status` plus an out-parameter        | `ktl::Result<T>`               |
| `bool` or sentinel plus an out-value  | `ustl::Option<T>`              |
| several out-parameters                | a returned `struct`            |
| pointer plus length                   | `std::span<T>`                 |
| index loop only to reach each element | range-for                      |
| hand-written find, fill, copy or any  | `std::ranges` algorithm        |
| the same constraint on two templates  | a named `concept`              |
| function pointer plus `void *`, used  | a constrained template or      |
| only during the call                  | `FunctionRef` (across `.cpp`)  |
| the same, but stored for later        | `ustl::function::Function`     |
| `memcpy` to reread an object's bytes  | `std::bit_cast`                |
| `reinterpret_cast` on raw storage     | `ustl::mem::start_lifetime_as` |
| tag overloads that choose by type     | `if constexpr` or a `requires` |

Keep the left column where the right one does not fit: an out-parameter the
caller accumulates into across calls (`RemapFlush *out_flush`) is in-out state,
an exported or assembly-facing entry stays C, and an index loop stays when the
index is the point.
