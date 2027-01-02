# cpp26-refactor: replace older C++ techniques with the C++20 to C++26 form

**Date**: 2027-01-02
**Status**: Implemented

## Request

Where a newer C++ feature does the same job as an older technique, keep only the newer one. The rules are in
`.agents/skills/language/modern-cpp-development/references/cpp26.md`; this plan says where they apply in `kernel/` and `system/` and in what order other agents take them.

Out of scope: changes of behaviour or of an interface, renames, C++ modules, coroutines, and anything that waits for reflection or contracts, which the compiler does not have.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| `const` and non-`const` pairs (about 145 by script, most of them in ustl) | merge all / merge only bodies that do something / leave | only bodies that do something; a pair of `return m_x;` keeps its two signatures | — | as recommended, 2027-01-01; set by the agent at the user's request |
| `kernel/lib/gktl/include/gktl/batch.hpp`: no file includes it, and it names `ustl::traits::IntegralConstant`, which does not exist | convert / delete / leave | ask what it was for; do not convert code nobody compiles | — | delete, by the user, 2027-01-01 (T-0118) |
| Sites where a technique would hold a rule that a comment holds today (`references/techniques.md`): `mm::AccessedVisitor` with its `void *context` through the address space, the mappings and the page table; `TickBroadcast`'s public constructor; `irq::Domain::find_line()`, which accepts a temporary guard | fold into the steps below / one proposal each / leave | one proposal each: they change an interface, which the steps below never do | — | left as they are for now, by the user, 2027-01-01 |

## Steps

Each numbered step is one task for one agent, in its own worktree, and a commit per library inside it. The counts are from 2027-01-01 and are a guide, not a target: a site that fails a condition of the guide stays, and the report names it. Take a ticket for the step before starting.

1. **Names and spellings.** Done in `fa1a30c1c`, see `RESULT.md`. `typedef` to `using` (13). The `ustl::traits::` aliases of `std` (46), then `ustl::move` and `ustl::forward` (339 in 92 files). Delete an alias header once it has no user; `PtrDepth` and `InvokeArgs` are not aliases and stay. First because it touches many lines and changes no code: compare the kernel image's disassembly before and after. Run it while few branches are open.
2. **Comparisons.** Done in `da9970189`, see `RESULT.md`. Remove each `operator!=` that negates an `operator==`: `time/timer.hpp` and the three iterator headers of ustl's intrusive containers. Replace `gktl::mixin::Comparable`, whose only user is `SchedulerState`, by an `operator==` that compares addresses, and delete it.
3. **Traits.** Done in `000271e95`, see `RESULT.md`. The 8 `void_t` specialisations in ustl to `requires`; `ALWAYS_FALSE` in `bitfields.hpp` to `static_assert(false)`; `IsUserPtr` and the 32 lines of `WireObjectTraits` in `eftl/elf/checked_reader.hpp` to a `concept` or a `bool` variable.
4. **Packs.** Done in `000271e95`, see `RESULT.md`. ktest's `AllOfMatcher` and `AnyOfMatcher`; ustl's `TypelistElement`, `InvertTypelist`, `TypeAlgos::Find` and `Filter`, `FindMethod` in `dyn.hpp`, `LocatedField` in `bitfields.hpp`. One commit each. `bitfields.hpp` is under every register access, so compare its disassembly.
5. **Dispatcher registry.** Done in `63873b171`, see `RESULT.md`. `ConcreteLookup` in `object/types.hpp` and `dispatch_matching` in `dispatcher_dispatch.cpp`. After T-0075, which is changing the same types.
6. **CRTP.** Done in `d048765ab`, see `RESULT.md`. `SegmentBase`, `DynBase` and `Observable` in eftl, then `ktest::Fixture`. After T-0002, because eftl's host tests do not all build. `X86PageTableImpl` is judged last and may stay: nearly every member would become a template.
7. **Deleted copies.** Done in `028fbc4b4`, see `RESULT.md`. The `USTL_NOCOPYABLE` family (46 uses, 36 files) to the deleted functions, with a reason in the `delete` where a comment gives one today.
8. **Pairs.** Done in `4144d9b87`, see `RESULT.md`. As the first decision says.

Judged already, and staying CRTP: `X86PageTableImpl`, `RefCounted`, `CpuLocal::Current`, `RegisterLayout`, `RegisterBase`, `SysReg`, `ProtocolServer`, the block server, `SegmentObserver`, `SoloDispatcher`, `PeeredDispatcher`, `AutoCommand`.

Steps 1, 3 and 4 touch the same ustl headers and run one after another. Steps 2 and 7 can run beside them if they leave ustl to the end. `kernel/include/ours/task/scheduler.hpp`, `kernel/kernel/task/scheduler.cpp` and the files of T-0091 to T-0098 are being changed by others: leave them until those land.

## Files

Named in each step. New: this plan and `cpp26.md`. Changed: the skill's `SKILL.md` and `vocabulary.md`, which point to it.

## Test plan

- Every step: `cpp-write-and-verify`, the library's host tests, then `verify` for what the kernel links. Both images boot and the scoped `ktest` suites pass.
- Steps 1 to 5: no change in the disassembly of the functions touched, or the difference explained in `RESULT.md`.
- Step 6: a `static_assert` on `sizeof` and the field offsets, added in a commit before the change.
