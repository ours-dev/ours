# ci changes

## The pin of upload-artifact is a commit again (2026-12-24)

**Files**
- `.github/workflows/ci.yaml` — the two `actions/upload-artifact` pins.

**Symptom**
Every CI job failed while being set up: `Unable to resolve action
actions/upload-artifact@cf430e...`, "unable to find version". No step ran.

**Cause**
`64615f81` dropped five characters from the middle of the hash on both lines,
leaving 35 of 40. Nothing local reads the pins, and GitHub is the first thing
that does.

**Change**
The hash is v7.0.2's again, `cf430e030ddbb5b0abf93d22962f4752f3646cd9`.

**Reference**
None.

**Verification**
Each pinned action of the workflows resolves upstream to the tag its comment
names. `./ours ci all --base 82d47ec1` on the branch: the script tests, both
boots, the host tests and the kernel tests pass; `lint-docs` and
`verify-comments` fail on files this change does not touch. Not yet run on a CI
runner.

**Deliberately not done**
- The two failing checks. `verify-comments` reports comments of
  `system/lib/lockdep` that name Zircon; `lint-docs` two documents with no date
  line.
- A local check that a pin is a full commit hash.

**How it was found**
The CI run of the baseline after a push.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.

## The nightly run happens, and leaves out what CI leaves out (2026-12-24)

**Files**
- `tools/ours/ci.py` — `./ours ci nightly`, `NIGHTLY`, `runner_test()` shared with `verify`
- `tools/ours/tests/test_ci.py` — `NightlyTest`
- `.github/workflows/nightly.yaml` — the two boot steps are one call of `./ours ci nightly`
- `.agents/skills/verify/SKILL.md` — what the nightly run boots
- `docs/repairs/261215/ci.md` — the nightly run leaves the test out too

**Symptom**
`gh run list --workflow nightly.yaml` answered 404: the nightly run had never happened.

**Cause**
GitHub reads `schedule` and `workflow_dispatch` only from the default branch. That was `main`, a
Bazel tree 2403 commits behind the baseline with no `nightly.yaml`. A second fault waited behind
the first: the workflow called `./ours test` itself, so its NUMA boot would have run
`Timer.ForwardLatenessHoldOffAndRestartCancel`, which is recorded to fail on every run on a CI
runner. The list of tests a runner leaves out was in `./ours ci`, and the workflow went round it.

**Change**
The repository's default branch is now `baseline/20260824`, a setting on GitHub and in no file. A
new dated baseline has to be made the default again.

```yaml
# before
./ours test --profile high-mem --out out/ci-highmem.x86 --timeout 180 --no-tests
./ours test --profile numa --out out/ci-numa.x86 --timeout 180
# after
./ours ci nightly
```

A failed profile no longer stops the next one.

Set aside: `nightly.yaml` alone on `main` with `ref:` naming the baseline (two copies of one file,
a branch name in it); moving `main` up to the baseline (the run would test old code as soon as
`main` stopped moving).

**Reference**
None, this project's own tooling.

**Verification**
`NightlyTest` failed before `nightly` existed and passes after; the script tests: 410 run, 2
skipped, none failed. `./ours ci nightly` on a developer's Mac: `high-mem` boots both images;
`numa` boots both and `ktest` passes 224, 27 skipped, 1 left out. After the setting GitHub lists
`nightly` as an active workflow. Not yet run on a CI runner.

**Deliberately not done**
- The timer test is still not run on a runner (`docs/repairs/261215/ci.md`).
- A failed nightly run uploads nothing, so its boot logs are lost with the runner.

**How it was found**
`gh run list --workflow nightly.yaml`, then `git ls-tree origin/main .github/workflows/`.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.
