# ktest-hsien-oop: ktest and hsien move from procedural to object-oriented code

**Date**: 2026-11-18
**Status**: Done

## Request

The user (2026-11-18): "refactor ktest and hsien. Use OOP not POP." Scope is `kernel/lib/ktest` and `system/lib/hsien`: state owned by objects with verb interfaces instead of free functions over globals and plain structs. Stateless helpers (`matches_filter`, `shuffle`, `in_shard`, `parse_*`) stay free functions, as `modern-cpp-development` allows. The console lines (the host's contract with `kshell_run.py`) do not change.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Starting point | continue the uncommitted half-finished refactor / restart from HEAD | continue | None | continue, 2026-11-18 |
| `hsien::Reporter` polymorphism | concept + template parameter / abstract base class with virtual `report()` / function pointer wrapped in a class | concept + template | None | abstract base class, 2026-11-18 |
| Where `Environment` lives | keep in ktest / move into hsien | keep in ktest | None | move into hsien, 2026-11-18 |
| How much of the environment hsien owns | class and registry / the walk too | class and registry | None | class and registry, 2026-11-21 |
| How far the command object goes | a class wrapping the function / a pure planning object with host tests | pure planning object | None | pure planning object, 2026-11-22 |
| How tests read run options | keep free functions / `ktest::options()` returning an object | `ktest::options()` | None | `ktest::options()`, 2026-11-21 |
| Where the active test's state lives | inside `ActiveTest`, static / on the runner's stack, `ActiveTest` a slot | inside, static | None | inside, static, 2026-11-21 |

## Steps

1. Finish the half-done refactor so it builds, passes and boots: revert the unfinished `Environment` rename, add `override` to test environments, drop the unused second `gktl::Options`. Verified by `boot_check.py` and `ktest all` on dbg. Commit `refactor(ktest): the runner becomes a Run object, records move into their classes`.
2. Fix the `sel=list`/`sel=death` word count (was `docs/repairs/261118/ktest.md` item 1). Commit `fix(ktest): sel=list and sel=death stop rejecting their own word`.
3. hsien's `Reporter` becomes an abstract base class, `TestRecord::run` and `TestRegistry` replace `run`/`section_*`, and ktest's `Run` owns its reporter. Commit `refactor(hsien): Reporter is an abstract class, TestRegistry owns the record loop`.
4. Move `Environment` and its registry into hsien; ktest keeps the walk and its framing, and the unused stage virtuals go. Commit `refactor(hsien): Environment and its registry move into hsien`.
5. ktest's published test state becomes one `ActiveTest` object in static storage. Commit `refactor(ktest): the published test state becomes one ActiveTest object`.
6. Fix the runner's own words missing from the tests' options. Commit `fix(ktest): the runner's own words reach the tests' options again`.
7. Run options become a `TestOptions` object read through `ktest::options()`. Commit `refactor(ktest): run options become a TestOptions object`.
8. Fix the option bound counting `sel=`. Commit `fix(ktest): the option bound stops counting the selection word`.
9. The command line becomes a pure `CommandLine` object with host tests; `Run::Entry` replaces `enter()`/`leave()`. Commit `refactor(ktest): the command line becomes a pure CommandLine object`.

## Files

- Step 1: `kernel/lib/ktest/**`, `kernel/tests/ktest_fixture_test.cpp`, `docs/changes/261118/ktest.md`, `docs/repairs/261118/ktest.md`.

## Test plan

Each step: host `ktest-test` green, `boot_check.py` dbg and rel PASS with host tests, and on dbg `ktest all` and `ktest sel=all shuffle repeat=2 shard=0/2` with `failed=0`.
