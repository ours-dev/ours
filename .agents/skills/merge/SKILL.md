---
name: merge
description: Integrating task, batch, and trunk branches across the 5-tier branch hierarchy (<task> -> batch/<name> -> develop -> main -> baseline/<YYYYMMDD>). Use whenever a branch or batch is to be merged or integrated (合并) into batch/<name>, develop, main, or baseline/*, or when pulling the trunk into a branch, before running any git merge, while resolving conflicts, and for the shared-checkout dance whenever the target checkout is dirty.
---

# Merge and Batch Integration

## The 5-tier branch hierarchy

| Tier | Branch | Role | Gate before landing here |
|------|--------|------|--------------------------|
| 1 | `<type>/<task>` | Single task (`feat/T-0123`, `fix/T-0124`) | Task-level scoped `./ours commit` (fine-grained module/host tests, `dbg` only for internal `.cpp`) |
| 2 | `batch/<name>` | Batch integration branch for a multi-task batch | Each task lands here first; never skip to `develop` mid-batch |
| 3 | `develop` (or newest `baseline/*` before `develop` exists) | Latest daily integration trunk | Batch-level `./ours commit --base develop` (both boots `dbg`+`rel`, full affected subsystem scopes, all host tests) |
| 4 | `main` | Most qualified latest stable trunk | `./ours commit --full` + full CI green |
| 5 | `baseline/<YYYYMMDD>` | Frozen milestone snapshot cut from `main` at stable stages | Cut from verified `main`; hotfixes only |

In all commands below, `<trunk>` means `develop` (or the newest `baseline/*`
branch in older checkouts without `develop`). `./ours merge` detects `<trunk>`
automatically unless `--into TARGET` is passed.

## Batch integration protocol (mandatory for multi-task batches)

When an agent receives a batch of multiple tasks (whether executed serially or
by parallel subagents):

1. **Create one batch branch off `<trunk>`:**
   `./ours wt batch/<name>` (from `<trunk>`; automatically runs
   `./ours setup hooks` in the new worktree).
1. **Run each task off `batch/<name>`:** every subagent or task branch
   (`<type>/<task>`) branches from `batch/<name>` in its own worktree, verifies
   its own scoped slice (`./ours commit`, fast Option A tier), and merges into
   **`batch/<name>`** — **never directly into `<trunk>`**.
1. **Integrate the completed batch into `<trunk>` once:** only after **all**
   tasks in the batch have landed on `batch/<name>`:
   - Pull `<trunk>` into `batch/<name>` once (`git merge <trunk>`), resolving
     all conflicts in one pass.
   - Verify the whole integrated batch once on `batch/<name>`:
     `./ours commit --base <trunk>`.
   - Run `./ours merge batch/<name>` and land `batch/<name>` into
     `<trunk>` once with `git merge --no-ff batch/<name>`.

Why: `<trunk>` moves rapidly under parallel agents. Landing tasks one by one
multiplies conflict resolution and full boot cycles by N and exposes half-done
batches to other agents.

## The two-way merge order (single branch or completed batch)

1. **Target into the source branch, in the source branch's worktree.**
   `git merge <target>` (e.g. `git merge develop` on `batch/<name>`, or
   `git merge main` on `develop`). Resolve every conflict here, where the
   branch's tests and `kernel-design` ADRs are at hand. Read both sides' change
   records (`docs/changes/<YYMMDD>/<module>.md`) first: append-only records
   concatenate; deleted files superseded by a newer mechanism stay deleted;
   both sides' enums union.
1. **Verify the merged source branch.**
   - Into `develop` / `baseline/*`: `./ours commit --base <trunk>` (runs
     `./ours check`, tool tests if touched, full host tests, both `dbg` + `rel`
     boots, and the union of subsystem `ktest` scopes changed on the branch).
   - Into `main`: `./ours commit --full` (every kernel test + host tests + both
     boots).
   - If the branch touches disk/filesystem code, attach the disk
     (`DISK=<file> ./ours commit --base <trunk>`).
1. **Source branch into the target, in the target's checkout.**
   Run `./ours merge <branch> [--into <target>]` first (it stops if
   `<target>` is not yet merged into `<branch>`). Then merge with
   `git merge --no-ff <branch>` so `<target>` keeps one clear integration
   commit and `<branch>` remains clean. Use `--ff-only` only for a one-off
   hotfix that will not continue.

## The shared-checkout dance

The `<trunk>` checkout often carries other sessions' uncommitted work. Staged
entries would ride into your merge commit and dirty collisions block git.

1. Run `./ours merge <branch> [--into <target>]` from any worktree. It
   changes nothing and exits with a verdict:
   - **`0` (merge now):** merge immediately. If uncommitted paths exist in
     `<branch>`'s own worktree, decide whether they belong in the branch first.
   - **`3` (a few quiet files in the way):** <= 5 (`FEW`) files untouched for
     >= 2 hours (`QUIET`). Stash only those paths
     (`git stash push -- <paths>`), merge, verify
     `git stash show -p | git apply --check -`, then `git stash pop`. Report
     exactly what was stashed and popped.
     - *Identical files* (already matching `<branch>`): stash with the exact
       `git stash push` command printed, merge, then **drop** that stash
       instead of popping.
     - *Untracked or ignored collisions:* ask the user before overwriting.
   - **`4` (stop):** staged work exists, > 5 files collide, live files changed
     recently, `<target>` is not yet in `<branch>`, or the branch's exact tree
     has no recorded verification pass for a protected trunk (`develop`,
     `main`, `baseline/*`). Stop and follow the printed reasons (never unstage
     another session's index).
1. **Hard verification gate (`.githooks/pre-merge-commit`):**
   Merges into `develop`, `main`, or `baseline/*` are also enforced by the
   `pre-merge-commit` git hook (which calls `./ours merge
   --pre-merge-hook`). `./ours setup hooks` (run automatically by `./ours
   worktree`, or across existing worktrees with `--all-worktrees`) also sets
   `--no-ff` on protected trunks so plain `git merge` cannot bypass the hook via
   fast-forward. Code and tool merges cannot commit until `./ours commit --base
   <trunk>` (or `./ours commit --full` for `main`) has passed on a clean
   worktree and recorded the branch's git tree OID in the shared ledger.
   Docs-only branches and task merges into `batch/<name>` pass without a boot
   gate.
1. After merging (and popping/dropping stashes), run the printed
   `./ours merge --after <branch> [--into <target>] --dirty N`.
   - Exit `0`: landed byte-identical to `<branch>`'s verified tree (no second
     boot needed).
   - Exit `3` (new tree): boot and verify in the target worktree's own `--out`.

## Automatic post-merge wrap-up (no confirmation needed)

Once a merge into `develop` passes `./ours merge --after` with exit `0`, finish
the full wrap-up automatically without stopping to ask the user:

1. **Clean up merged worktrees and local branches:** if `<branch>`'s worktree
   is clean, run `./ours wt rm <branch>` and `git branch -d <branch>` (for a
   `batch/<name>`, also remove any fully merged child task worktrees/branches
   that are clean). Skip any worktree with uncommitted files and report it.
1. **Sync closed tickets to GitHub:** if `.githooks/post-merge` closed one or
   more `T-NNNN` tickets, run `./ours ticket sync <T-NNNN...>` so the
   corresponding GitHub Issues close and `origin/tickets` stays up to date.
1. **Push `develop`:** run `git push origin develop`. (Pushing `main`,
   force-pushing, or deleting remote branches still requires explicit user
   confirmation.)

## Commit message format

- Into `develop`: `merge(develop): <branch> into develop`
- Into `main`: `merge(main): develop into main`
- Into `batch/<name>`: `merge(batch/<name>): <task-branch> into batch/<name>`
- Into `baseline/<YYYYMMDD>`:
  `merge(baseline): <branch> into baseline/<YYYYMMDD>`

The body states what landed, any non-obvious conflict resolutions, and the
verification verdict with counts. Never run `git add` before a merge commit.
