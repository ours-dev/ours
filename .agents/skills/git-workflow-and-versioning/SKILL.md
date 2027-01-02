---
name: git-workflow-and-versioning
description: Git branching, mandatory worktree isolation (`./ours wt`), atomic commits, ticket trailers, and bisect workflow for ours. Use when starting a new feature/fix in a fresh worktree, branching, staging, committing, or bisecting regressions ("开新工作树", "新建分支", "怎么提交", "git bisect 定位回归"). For merging branches with develop, main, or baseline/*, use the merge skill.
---

# Git Workflow and Versioning

Treat commits as verified save points, worktrees as isolated sandboxes, and
history as architectural documentation.

## Branching and worktrees in `ours`

Branches follow a 5-tier hierarchy (`merge` skill):
- **`<type>/<task>`** (`feat/T-0123`, `fix/T-0124`, `refactor/T-0118`): single
  task in its own worktree (`./ours wt`).
- **`batch/<name>`** (e.g. `batch/mm-cleanup`): batch integration branch cut
  from `develop` (or newest `baseline/*` until `develop` exists). When working
  on a multi-task batch, every task branch cuts from and merges back into
  `batch/<name>` — never directly to `develop` one by one.
- **`develop`** (or newest `baseline/*` before `develop` exists): latest daily
  integration trunk. Completed batches land here once via `merge`.
- **`main`**: most qualified latest stable trunk, updated from `develop` once
  `--full` and CI are green.
- **`baseline/<YYYYMMDD>`**: frozen milestone snapshot cut from `main` at a
  stable stage (hotfixes only).

- **Isolate parallel work with `./ours wt`:** never share a dirty branch
  checkout across unrelated tasks. Each worktree gets its own branch and its
  own `--out out/<lane>` build directory; clean up finished worktrees once
  merged.
- **Integrating upward:** always follow the `merge` skill (target into source
  first, verify on source, `./ours merge <branch> [--into <target>]`,
  then `git merge --no-ff <branch>`).

## Atomic commits and scope discipline

1. **One logical change per commit:** separate refactors, naming fixes,
   behavior changes, and doc updates into distinct commits so any single
   change can be reviewed, bisected, or reverted cleanly.
1. **Explicit paths on shared checkouts:** the root baseline checkout often
   holds other sessions' work in progress. Never run `git add -A` or
   `git add .` — always pass explicit file paths (`./ours commit -m MSG
   PATH...` or `git add -- PATH...`) and confirm `git diff --cached --stat`
   contains only your files.
1. **Commit messages follow `.gitmessage`:**

   ```text
   <type>(<scope>): <short imperative summary>

   <why this change exists, which hypothesis held, and how it was verified>

   Ticket: T-NNNN
   ```

   - Accepted types: `feat`, `fix`, `refactor`, `perf`, `test`, `docs`,
     `style`, `chore`, `ci`, `deprecate`, `release`.
   - **Ticket trailer (`Ticket: T-NNNN`):** include it **only** on the final
     commit that completes a claimed ticket (`./ours ticket list`), never on
     partial intermediate commits — a git hook closes the claimed ticket
     automatically when that commit lands on `develop` (or the newest
     `baseline/*` until `develop` exists).

## Pre-commit gate (`./ours commit`)

Use `./ours commit -m MSG PATH...` as the default commit command:
- Runs `./ours check` (clang-format on changed lines, clang-tidy, GN format,
  comment/API-doc checks, doc layout lint, agent catalog check).
- Runs the scoped host tests, QEMU boots, and `ktest` suites from
  `build/test_scopes.json` (skipping unchanged artifact hashes across
  worktrees).
- Stages only `PATH...` and commits if and only if every check passes.
- Preview what will run with `./ours commit --plan`.
- Note: if a file deletion is already staged, unstage it first before calling
  `./ours commit`.
- Never commit generated build outputs (`out/`), temporary logs, or
  unrequested changes to `kernel/kernel/task/fair.*` (Hands Off).

## Debugging regressions with `git bisect`

Run `git bisect` in a dedicated worktree (`./ours wt`) so you never
disturb the main checkout:

```bash
git bisect start HEAD <known-good-rev>
git bisect run sh -c './ours test "Suite.Case" --out out/bisect'
```

Return exit code `125` (`git bisect skip`) on commits that fail to compile so
unbuildable revisions are not misclassified as bad.

## Red flags

- Running `git add -A` or committing unrelated dirty files from a shared
  checkout
- Adding `Ticket: T-NNNN` to a partial commit that does not finish the fix
- Mixing formatting churn on untouched lines with behavioral edits
- Merging individual tasks straight to `develop`/`baseline/*` instead of
  landing the whole batch on `batch/<name>` first (`merge` skill)
- Force-pushing or rewriting commits already on `develop`, `main`, or
  `baseline/*`

## Verification

- [ ] Only the intended files are staged (`git diff --cached --name-only`)
- [ ] Commit does one logical thing and message explains why
- [ ] `Ticket: T-NNNN` appears only on the completing commit
- [ ] `./ours commit` (or `.githooks/pre-commit` + `verify` for docs/code)
      passed cleanly
