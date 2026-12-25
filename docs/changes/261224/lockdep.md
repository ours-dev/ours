# lockdep changes

## Comments that name no other kernel (2026-12-24)

**Files**
- `system/lib/lockdep` `include/lockdep`, `test/smoke.cpp` — comments; the
  submodule pointer moves with them.

**Symptom**
`scripts/verify_production_comments.py` refuses the comments of lockdep that
name Zircon or Linux, so a push that changes any C++ fails CI.

**Cause**
The comments explained the design by comparison with those kernels. The check
had not yet run on a CI runner.

**Change**
Each comment says the thing itself. No line of code changes.

**Reference**
None.

**Verification**
`verify_production_comments.py` passes, the submodule's diff has no line that is
not a comment, and `./ours test` passes.

**Deliberately not done**
Recording the correspondence with Zircon anywhere else.

**How it was found**
Running CI's checks locally. An uncommitted change in the root checkout had
removed the names and left about twenty sentences cut off; this completes it.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.
