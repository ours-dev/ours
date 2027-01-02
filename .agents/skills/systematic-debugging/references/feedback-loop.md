# A feedback loop for a kernel bug

Before forming a hypothesis, have one command that fails on this bug, that you
have run, and whose verdict does not need manual interpretation. Without it,
reading code only produces stories.

## Pick the cheapest loop that reaches the bug

- **Host-buildable library or `:core` logic:**
  `./ours test //path/to:target` or `./ours test 'Suite.Case'` (add
  `--profile asan`, `--profile tsan`, or `--profile lsan` for memory/race bugs).
- **One kernel test suite:**
  `./ours test 'Suite.Name'` (builds and boots `dbg` only), or
  `./ours ktest --out out/<lane> 'ktest sel=Suite.Name'` when already built.
- **Boot / panic / userspace check:**
  `./ours test --out out/<lane> --no-tests` (boots `dbg` and `rel`).
- **One-shot debugger capture at panic or breakpoint:**
  `./ours debug --break vpanic --run cpus --run kthread` (or add
  `--type 'ktest sel=Suite.Name'`).
- **"It used to work":** `git bisect run` in a separate worktree
  (`./ours worktree`), returning exit code `125` (`git bisect skip`) on commits
  that do not build.

What each command prints and how to read a lockup report are in
[verify](../../verify/SKILL.md) and
[verify/references/debugging.md](../../verify/references/debugging.md).

## Tighten the reproducer

- Cut to the smallest case that still fails: one `Suite.Case`, then minimal
  setup steps.
- Assert the exact violated invariant, not merely "did not crash".
- Run with `--smp 1`: a failure that persists on 1 CPU is deterministic logic;
  one that vanishes points straight to a cross-CPU race.

## Amplify an intermittent failure

Raise the trigger rate until it fails reliably in seconds, using `--repeat N`
(builds once, stops at the first failing run so the logs are preserved):

```bash
./ours test 'Suite.Name' --repeat 50
./ours test --profile numa 'Suite.Name' --repeat 20
./ours test --profile tsan //path/to:host_test
```

For raw kernel-shell commands outside `ktest`, cap a loop over `./ours ktest`
and stop on the first non-zero exit. Adding CPUs (`--smp`), enabling
`--profile numa`, or narrowing the window around the suspected race increases
hit rate.

## Probe cleanly

- Prefer `./ours debug` breakpoints and `$current` / `$sched` / `$cpu` / `cl`
  inspection before adding logs (logs perturb race timing).
- When temporary logs are necessary, give every line one unique prefix so a
  single search removes all of them before committing.
- Always search QEMU serial logs with `grep -a` (serial captures contain NUL
  bytes that make plain BSD `grep` report zero matches).

## Finishing

Turn the smallest reproducer into a failing test before applying the fix, state
in the commit message which hypothesis held, and check for siblings with
`variant-analysis`. If no automated loop can be built, say what was tried and
ask the user what hook or environment is needed.
