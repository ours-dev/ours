# cpp26-refactor: what each step of the plan delivered

**Date**: 2027-01-01

## Delivered
Step 1, names and spellings, merged into `baseline/20260824` as `fa1a30c1c`. 142 files, no change of behaviour or interface.

| Commit | What |
|---|---|
| `95b87f7a5` | `typedef` to `using` |
| `7eb22d579` | the `ustl::traits::` aliases to the `std` names |
| `0a477262a`, `744dcf0f5`, `e46937ae4`, `78119fe44`, `bdc4dffbb` | `ustl::move` and `ustl::forward`, one commit a library |
| `089f029d4` | eight headers that only renamed `std` deleted |

Step 2, comparisons, merged from `refactor/T-0106` in `da9970189`. No change of behaviour or interface.

| Commit | What |
|---|---|
| `986513bab` | the `operator!=` of `ListIter`, `SlistIter` and `TreeIter` removed; their tests compare a mutable with a const iterator |
| `237b3e965` | `SchedulerState` has its own `operator==`; `gktl::mixin::Comparable` and `Deadline`'s `operator!=` deleted |

Step 3, traits, merged from `refactor/T-0107` in `000271e95`. No change of behaviour or interface.

| Commit | What |
|---|---|
| `69d06f742` | the 8 `std::void_t` specialisations of ustl to `requires`; `ALWAYS_FALSE` and `MissingId` to `static_assert(false)` |
| `1e07ae50b` | 31 specialisations of `WireObjectTraits` to one list in the concept `ElfWireObject` |
| `8552c0753` | `SysRegIo`'s two `!std::is_same_v<Tag, Tag>` to `static_assert(false)` |
| `cc1a45af9` | `IsUserPtr` to the `bool` variable `IS_USER_PTR` |

Step 4, packs, merged from `refactor/T-0108` in `000271e95`. No change of behaviour or interface.

| Commit | What |
|---|---|
| `c13153e49` | ktest's `AllOfMatcher` and `AnyOfMatcher`: a structured binding pack, and one `template for` over the children's descriptions |
| `f352c725d` | `PackOptions` packs from the defaults outwards; `TypelistElement`, `InvertTypelist` and `Typelist` deleted |
| `08e77d701` | `first_true()` and `TypeAt` in `ustl/util/type_list.hpp`; `TypeAlgos::Find` and `Filter` on them, with a new test |
| `c7fcabb45` | `Dyn::MethodOf` from `index_of()`; `FindMethod` deleted |
| `c6a6b31c4` | `bitfields.hpp`: one `lay_out()`, one `OptionOr` for the six option lookups, `IS_FIELD`, `has_duplicate_ids()` |

Step 5, the dispatcher registry, merged from `refactor/T-0110` in `63873b171`. No change of behaviour or interface.

| Commit | What |
|---|---|
| `05edf3ffd` | `dispatch_matching` walks the kinds with one `template for`; the three hook predicates are concepts on the function it calls, and the predicate that was always true is gone |

Step 6, CRTP, merged from `refactor/T-0112` in `d048765ab`.

| Commit | What |
|---|---|
| `dd049f8dc` | T-0002: `BasicImage` holds its file; `Parser::parse()` returned a `Binary` that read through a reference into a moved object |
| `f49a0d775` | T-0002: the other five broken eftl host tests, and all six run with the rest |
| `46d2a1aa3` | `SegmentBase`, `DynBase` and `Observable` take `this auto const &self` |
| `f788a009b` | `ktest::Fixture` is a plain class: `run_fixture()` calls SetUp and TearDown on the test's own type |

`X86PageTableImpl` keeps CRTP. `LastLevelGuard`, a member type, holds a `Derived const &`, and the walks name `Derived::Format` or `Derived::top_level()` in 15 places, as a type or a template argument: case 3 of the handbook's list. Every walk would become a template on its own object besides.

Step 7, deleted copies, merged from `refactor/T-0114` in `028fbc4b4`.

| Commit | What |
|---|---|
| `eddf91f56` | 45 classes in 36 files delete their two copy functions themselves, each with the reason in the `delete` |

Step 8, pairs, merged from `refactor/T-0116` in `4144d9b87`. The rule is in the handbook, `cpp26.md`, "One body for const and non-const".

| Commit | What |
|---|---|
| `be5cc156f` | ustl: 18 lookups of the intrusive containers and 3 reads of `DirectMemory` are one function each; 6 `header()` keep the `const` form alone; new `ustl::traits::ConstLike` |
| `3918c33ed` | `PageFrame::as()` and `try_as()`, `VmPageList`'s `Node::at()`, `SoaObjectPool::column()`, ktest's `find_slot()` |

Of 178 pairs 32 are gone and 146 stay: 70 are a lone `return`, 16 are only declared in the class, 4 belong to a set with a `&&` overload, and 56 have bodies that differ, nearly all by `Iter` and `IterMut`. `PerCpu::for_each()` is one of those: its two bodies call `ref_mut()` and `ref()`.

After the steps, `gktl/batch.hpp` is deleted in `ab21100de`, merged in `124093621`, as the user decided.

## Verification
- Code: each of the 1265 objects of `out/bringup.x86` disassembles to what it did before. The one difference is the mangled name of functions constrained by `std::invocable`.
- `./ours test --all`: both images boot, host tests 255 passed, kernel tests 418 passed, 0 failed, 20 skipped.
- After taking the baseline with T-0076 in it: each of the 1272 objects has the code of T-0076's own build. After the next one, `refactor/lock-acquire-release`, the branch's change was the same line for line, and `./ours commit --base` passed: 255 host tests, 393 kernel tests in 107 suites.
- `ktl/timed_loop.hpp` and `ustl/traits/ptr.hpp`, which this build does not compile, parse with the kernel's flags.

- Step 2: of 1267 objects, 1261 have the same code. The others are two ustl tests (a branch's polarity) and, in both images, `fair.cpp` (`evaluate_next_thread()`, `pick_thread()`, `profile_changed()`, `switched_to()`: 2 to 9 instructions fewer) and `io_bitmap.cpp` (`open_runs()`: 3 more). The optimiser chose other registers and branches; in the AST, the 10 calls of a written `operator!=` in each file are 10 rewritten calls of the same `operator==`.
- Step 2: `./ours test --all`: both images boot, host tests 255 passed, kernel tests 424 passed, 0 failed, 20 skipped.
- Step 3: each of the 1267 objects has the same code. A missing bit field ID and a register tag without an accessor are refused before and after; the compiler's note still names the ID. `WireObject` gives the same answer for the 31 types, 8 others, and the `const` form of each. `./ours test --all`: both images boot, host tests 255 passed, kernel tests 424 passed, 0 failed, 20 skipped.
- Step 4: every object of the kernel proper has the same code. `ktest_test.cpp` has one description function a pair of matchers where it had one a matcher, of the same length; `bitfields_test.cpp` has new tests. Nine layouts, one accepted and eight refused, get the same answer before and after. The front end takes as long as before (`fair.cpp`, `hpet.cpp`, `ktest_test.cpp`, median of 5). `./ours test --all`: both images boot, host tests 256 passed, kernel tests 424 passed, 0 failed, 20 skipped.
- Step 5: every object but `dispatcher_dispatch.cpp` has the same code. There only `rc_destroy()` differs: four destructor bodies that were functions of their own are inlined (about 100 bytes more in the release image), with the same jump table, destructors and tail calls. A hook with a wrong return type or without `const` is refused as before. `./ours test --all`: both images boot, host tests 255 passed, kernel tests 424 passed, 0 failed, 20 skipped.
- T-0002: the eftl host tests pass plain and under ASan, TSan and LSan (261 host tests each). The new check of `Binary` failed on the old code.
- Step 6: every object of the kernel and of phys has the same code; the two that differ are host tests that gained cases. `./ours test --all`: both images boot, host tests 261 passed, kernel tests 424 passed, 0 failed, 20 skipped.
- Step 7: all 1267 objects have the same code. 23 of the classes, those a test file can name, were checked to refuse copy and move, and a refused assignment prints the reason. `./ours test --all`: both images boot, host tests 255 passed, kernel tests 425 passed, 0 failed, 20 skipped. The debugger check failed once with the false alarm of T-0101.
- Step 8: every object of the kernel and of phys has the same code; the one that differs is a host test, by the line numbers of its asserts. `./ours test --all`: both images boot, host tests 256 passed, kernel tests 425 passed, 0 failed, 20 skipped. The tests of what a `const` and a non-`const` object get passed on the old code first.
- All steps together, at `4144d9b87`: `./ours test --all` with both images booting, host tests 263 passed, kernel tests 425 passed, 0 failed, 20 skipped, and the host tests under ASan, TSan and LSan. T-0026, flaky before this work, failed once while `refactor/T-0106` was verified and passed when run again.
- T-0118: nothing named the file, and it did not compile. `./ours test --all` on the baseline at `25dacdd7e` without it: both images boot, host tests 265 passed, kernel tests 433 passed, 0 failed, 20 skipped.

## Deviations from the design
- Step 8: the rule was the agent's to set ("先由你定规则再动手"), and is the plan's recommendation with two additions: a pair with one return type keeps the `const` form, and a set with a `&&` overload stays. `ConstLike` is new, because `auto &` cannot name a type that is not the member's own. `ustl/io/direct_memory.hpp` no longer includes `ours/types.hpp`.
- Step 7: the macros and their header are still there, for `system/lib/lockdep` alone, which is not versioned here (T-0115). The plan did not count its four uses, as `git grep` does not see them. Every class has a reason, not only those with a comment that gave one.
- Step 6: `Fixture` needed no explicit object parameter, and its two forwarding functions are gone. One behaviour changed: a fixture made from another runs its own SetUp, where the first one's ran and its own never did. No suite was written so.
- Step 5: `ConcreteLookup`, which the plan names, went with T-0075 before this step. An `on_zero_handles()` with a parameter is skipped without a diagnostic, before and after: T-0111.
- Step 4: `InvertTypelist` and `TypelistElement` were deleted, not rewritten: packing from the defaults needs no reversed list. In `bitfields.hpp` the plan names `LocatedField` only; the layout, the option lookups and the traits recursed in the same way and went with it, in the same commit.
None.

## Found along the way
- The debugger check failed twice with T-0101's false alarm, once on an image identical to the baseline's, and passed when run again.
- `ktl/xarray.hpp` does not compile by itself, before or after: it uses `FORCE_INLINE` without an include. Nothing includes it.
- `./ours commit` cannot take a deletion that is already staged: it stops after the tests with "pathspec did not match". Unstage it first.

- No code compares two `SchedulerState`s: the kernel builds with the comparison deleted. Step 2 kept it, as the plan says.

- The 31 ELF structures that `WireObject` lists are declared in `eftl/elf/checked_reader.hpp` and defined nowhere, and only `checked_reader_test.cpp` includes the header. Step 3 kept the list, as the plan says.
- A list that grows while it is walked cannot be written as `template for`, since a type is not a value without reflection: `DoPack` keeps its recursion. `FnList` and `fn_at()` in `dyn.hpp` keep theirs too: the struct is recursive so that a table is a literal type without a library header. `ALL_DISTINCT` beside them recurses over tails and was not named by the plan.

## Not done
- `ustl/traits/integral_constant.hpp` stays: `system/lib/lockdep`, which is not versioned here, uses `IntConstant`, and `git grep` does not see it.
- `mm::AccessedVisitor`, `TickBroadcast`'s constructor and `irq::Domain::find_line()` stay as they are; the plan says what each lets through.
- The libc headers keep `typedef`, since they are C.
- T-0115: lockdep's uses of the macros, and then their header.
- `Observable::make_observer()` and `Parser::parse()` have no caller outside the tests.
- `DispatcherList::first_named()` can now use `first_true()` from `ustl/util/type_list.hpp`.
