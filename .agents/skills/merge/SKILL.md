---
name: merge
description: Integrating branches with the baseline (baseline/20260824), both directions. Use whenever a branch is to be merged, integrated or 合并 into the baseline or 主线, or a baseline is to be taken into a branch, before running any git merge; while conflicts are being resolved; and for the shared-checkout dance whenever the baseline checkout is dirty. A merge done out of order (branch first, baseline later) turns every conflict into a double resolution and can land a boot-broken baseline.
---

# merge

The baseline branch (`baseline/20260824`, checked out at the project root) is
the line every topic branch grows from and lands on. Integration is two-way
and ordered, and the order is the whole skill: the baseline goes into the
branch first, the branch is verified whole on the target, and only then does
the branch go back.

## The order

1. **Baseline into the branch, in the branch's worktree.** `git merge
   baseline/20260824`. Every conflict is resolved here, on the branch, where
   the branch's tests and the skill `kernel-design`'s settled decisions are at
   hand. Read both sides' change records (`docs/changes/<YYMMDD>/<module>.md`
   on both branches) before deciding a conflict: they say what each side
   intended, and several conflict classes have a standing answer —
   append-only change records concatenate; a deleted file whose job a newer
   mechanism took stays deleted; both sides' enums union.
2. **Verify the branch's changes.** `./ours commit --base baseline/20260824` --
   the checks, the tools' tests if tools changed, the host tests, the boots,
   and every kernel test suite covering the modules changed on the branch
   (`build/test_scopes.json`), skipping images and suites that already passed
   for the same artifact hashes. Full `ktest sel=all` runs in CI (or locally
   with `--full` when desired). With the disk if the branch carries disk work
   (`DISK=<file> ./ours commit --base baseline/20260824`, never skipped). Then
   boot the shape each new suite needs. A conflict resolution that compiles
   but changes a walk's semantics passes nothing; run the suites that name the
   resolved feature.
3. **The branch into the baseline, in the baseline checkout.** `git merge
   --no-ff <branch>`. `--no-ff` on purpose: the baseline keeps one commit that
   says the branch landed, and the branch stays free to continue past the
   integration point. Run `./ours merge-check <branch>` first (below): it stops
   when the baseline is not in the branch, because step 1 was skipped or the
   baseline has moved since. When it is, `--ff-only` is the shape for a
   hotfix-shaped move the branch does not continue past.

## The baseline checkout is shared

The project-root checkout carries other sessions' work in progress -- at any
hour, hundreds of dirty paths, some of them files the merge must update. The
merge takes the index; their staged work would ride along, and their unstaged
files would block the merge outright. The dance:

1. `./ours merge-check <branch>`, from any worktree. It changes nothing. It
   compares what the merge writes with the dirty, untracked and ignored files of
   the baseline checkout, looks for staged entries, and ends with a verdict,
   which is also its exit status (`--help` lists them).
2. **Merge now** (0): merge straight away. If it says that uncommitted paths of
   the branch's worktree are left out, first decide whether they belong to the
   branch; if they do, commit them and verify again.
3. **A few quiet files are in the way** (3): at most 5 (`FEW`), none changed in
   the last 2 hours (`QUIET`), so their session has gone quiet; after minutes it
   may only be waiting for a build. `git stash push -- <those files>`, merge,
   then `git stash show -p | git apply --check -` before `git stash pop` -- the
   check refuses a pop that would strand conflict markers in a live session's
   tree. Say in the report what was stashed and popped, and in which order.
   - *Untracked* or *ignored* ones: a pop does not put an untracked file back
     over one the merge brought, and the stash leaves ignored files where they
     are, for the merge to overwrite. Ask the user about these.
   - *Identical* ones, usually work done in this checkout and committed on the
     branch: nothing of them can be lost, so neither their number nor their age
     counts, but git refuses to merge over them. Run the `git stash push` it
     prints for them, merge, and drop that stash instead of popping it.
4. **Stop** (4): it lists why. Staged work rides a merge commit into history,
   and unstaging another session's index is their call, not yours. When more is
   in the way, or it changed lately, the session is live: ask the user, since
   their WIP is not yours to park. When the baseline is not in the branch, go
   back to step 1 of the order; it names the files that will conflict there.

The stash list is shared by every worktree: find your entry by its message
before you pop or drop it.

After the merge, run the `./ours merge-check --after <branch> --dirty N` that
the first run printed, once every stash is popped or dropped. It says whether
the checkout returned to the dirty count it should have and whether anything is
left staged. Another session may have changed the count meanwhile: look before
you blame the merge.

## Verifying an integration

The merge commit's tree is what needs to boot, and it is often a tree that
was already verified: when `./ours merge-check --after <branch>` says that the
merge has the branch's own tree, the integration landed the verified tip
byte-identical, and re-running the boot adds nothing. Say that check and its
result in the report instead. When it says "a new tree" (3), because a
resolution leaned either way or a conflicted file was spliced, boot it, in the
target worktree's own `--out`, never a shared one.

## The commit

`merge(baseline): <branch> into baseline/20260824` for the way back; the
reverse direction names the branch it lands on. The body says what landed,
the resolutions a reader could not reconstruct from the diff, and the
verification with its counts. Never `git add` before a merge commit: the
index is the merge result, and pre-staged files sneak in.
