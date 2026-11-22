# ktest outstanding repairs

## 1. The FAILED line's check count only counts failed checks, so it always reads "N of N"

**Severity**
Low: a misleading console line, not a wrong verdict.

**Symptom**
A failing test prints `ktest: FAILED <name> (N of N checks failed)`: both numbers are the same whatever the test checked.

**Cause**
`ActiveTest::m_checks` (formerly `RunState::checks`) is incremented only in `record_failure`, the path a failed check takes. A passing `KTEST_EXPECT_*` expands to an `if` that does nothing when the condition holds, so it never reaches the active test, and the count of checks equals the count of failures. The host shim's `run_record` relies on this when it reports `checks()` as the failure count.

**Change**
Either count every check (each assertion macro calls a cheap `ACTIVE_TEST.record_pass()` on success, and `run_record` switches to the failure count `record.run` answers), or drop the "of N checks" part of the line. Counting adds an owner-thread check to every passing assertion; dropping the number changes the console contract, so `kshell_run.py` and the change record that pins the line need a look first.

**Reference**
GoogleTest prints failures without a total check count.

**Acceptance**
A deliberately failing test with three checks of which one fails prints `1 of 3 checks failed`, or the line no longer claims a total.
