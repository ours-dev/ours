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
