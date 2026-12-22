# A feedback loop for a kernel bug

Before forming a hypothesis, have one command that fails on this bug, that you
have run, and whose verdict does not need you. Without it, reading code only
produces stories.

## Pick the cheapest loop that reaches the bug

- **Library logic**: the host test binary, run from the build directory.
- **One kernel path**:
  `python3 scripts/kshell_run.py --out out/<lane> 'ktest sel=Suite.Name'`
- **The boot**: `boot_check.py --out out/<lane> --no-tests`, in
  `.agents/skills/verify/scripts/`.
- **"It used to work"**: `git bisect run` with one of the above.

`kshell_run.py` boots what is already built, so build first. Bisect in a
separate worktree (`scripts/new_worktree.py`), and `git bisect skip` a commit
that does not build, which would otherwise read as bad. What each tool prints
and how to read a lockup report is in [verify](../../verify/SKILL.md).

## Tighten it

- Cut to the smallest case that still fails: one test, then fewer steps.
- Assert the symptom that was reported, not "did not crash".
- Boot with `SMP=1`: a failure that stays is not a race.

## An intermittent failure

Raise the rate until it can be debugged. Loop with a cap and stop at the first
failure, since each run overwrites the log:

```bash
for i in $(seq 100); do
  python3 scripts/kshell_run.py --out out/<lane> 'ktest sel=Suite.Name' || break
done
```

More CPUs, `NUMA=1` on an `mm_numa=true` build, and a narrower window around
the suspected race also raise it.

## Then hypothesise

- Rank three to five causes before testing one. Each predicts something: "if X,
  then changing Y makes it pass". One that predicts nothing is dropped.
- Test one variable at a time, with the `lldb` tools before added logs.
- Give temporary logs one unique prefix, so one search removes them all. Search
  boot logs with `grep -a`.

## Finishing

Turn the smallest case into a test that fails, then fix. Say in the commit
message which hypothesis held. Then look for siblings (`variant-analysis`).

If no loop can be built, say so, list what was tried, and ask for what would
make one.
