---
name: incremental-implementation
description: Delivers multi-file kernel and system changes in verified vertical slices. Use when implementing a feature or refactor spanning multiple files, turning a PLAN.md into small atomic commits, or when a change feels too large to land in one step ("拆成小步", "分步实现", "按计划逐步落地", "break this refactor into incremental commits").
---

# Incremental Implementation

Deliver multi-file work in thin, compilable, verified slices: one slice, one
focused test pass, one atomic commit. Never accumulate hundreds of lines of
unverified kernel edits before booting QEMU.

Skip this skill for trivial single-file edits whose scope is already minimal.

## The slice loop

```text
  Plan slice -> Write failing test (TDD) -> Implement -> Check & Verify -> Commit -> Next slice
```

For each slice:
1. **Define the exact scope and non-goals** (typically one numbered step of
   `.agents/tasks/<topic>/PLAN.md`).
1. **Pin invariants first:** add `static_assert`s (size, offsets, concepts) or
   a failing host/`KTEST` reproduction (`test-driven-development`).
1. **Implement only this slice** following `modern-cpp-development` and
   `kernel-design`.
1. **Verify:** run `./ours check` (`cpp-write-and-verify`) and scoped
   `./ours test` (`verify`), plus `llvm-objdump` before/after on hot-path
   refactors.
1. **Commit atomically** via `./ours commit -m MSG PATH...`
   (`git-workflow-and-versioning`) before starting the next slice.

## Slicing strategies for `ours`

### 1. Vertical slice through real seams (preferred)

Build the minimal real path end to end across layers before adding options or
optimizations:
- Example: add minimal `VmoDispatcher` operation -> declare syscall in
  `system/public/ours/syscalls/*.gni` -> wire `ours::syscall::<name>()` ->
  exercise with one `KTEST` / shell check -> then add flags, edge cases, and
  batching in follow-up slices.
- Never route around a missing layer interface with an unrelated syscall
  (`kernel-design/references/layering.md` ADR-L6).

### 2. Risk-first slice

Prove the hardest kernel invariant first (locking protocol, memory layout, or
hardware handshake) before building plumbing on top:
- Example: model and verify a `ChainLock` transition (`formal-verify`) and its
  unit/stress test before migrating all callers.

### 3. Safe migration slice (for refactors)

When replacing a mechanism or type across many files:
- Slice 1: pin behavior and layout with tests/`static_assert`s.
- Slice 2: introduce the new mechanism beside the old (or migrate one library
  per commit, keeping both builds green at every step).
- Slice 3: remove the old helper once `git grep` finds zero callers — never
  leave two parallel mechanisms alive permanently.

## Core discipline

- **Simplicity first:** do not invent an abstraction for a single caller; three
  clear lines beat a premature framework.
- **Strict scope discipline:** do not reformat untouched lines, rename
  unrelated symbols, or fold opportunistic cleanups into a feature commit. File
  unrelated defects with `./ours ticket new`.
- **Naming first:** when a multi-step repair includes fixing misleading names,
  land the naming commit early rather than dropping it at the end.
- **Always green between slices:** every committed slice must compile cleanly
  and pass its task-level scoped `./ours commit` (module/host tests; full both-
  image integration runs once on `batch/<name>` before merging to `develop`).
- **Separate refactors from behavior changes:** preparatory refactoring lands
  in its own commit before the behavioral change so diffs stay readable and
  bisectable.

## Red flags

- Editing 5+ files before running a single build or focused test
- Mixing preparatory refactors, bug fixes, and new features into one commit
- Leaving dead parallel code paths after a migration slice
- Touching unrelated files "while I'm here"
- Re-running the exact same test command twice with no intervening edit

## Verification

- [ ] Every slice left the tree compiling and passing its scoped tests
- [ ] Refactors and behavioral changes landed in separate atomic commits
- [ ] No partial migration or unused old helper was left behind
- [ ] Final batch integration (`./ours commit --base develop`) passed before
      merging via `merge`
