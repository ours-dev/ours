# mm outstanding repairs

## 1. `PmNode.LowZonesKeepAReserve` fails on the default machine

**Severity**
Medium: a kernel test fails on the machine `verify` boots. Whether the reserve table or the test's expectation is wrong is not known.

**Symptom**
`python3 scripts/kshell_run.py --out out/<dir> "ktest all"` on the dbg image reports `ktest: FAIL PmNode.LowZonesKeepAReserve ../../kernel/tests/pm_node_test.cpp:1620: table_ok is false: each zone keeps 1/256 of the memory above it on its node`; 110 ran, 92 passed, 17 skipped, 1 failed. The boot check passes, since the test commands do not run at boot.

**Cause**
Not diagnosed. Seen on 2026-12-14 at `c7547a82c`, with and without the uncommitted change to `cow_page()`. The check compares every zone's `lowmem_reserve()` with the managed frames above it divided by `PmZone::LOWMEM_RESERVE_RATIO`.

**Change**
Print the zone, the request's highest type, the reserve and the frames above for the first mismatch, then decide which side is wrong.

**Reference**
Linux `setup_per_zone_lowmem_reserve()`.

**Acceptance**
`ktest all` reports `failed=0` on the default machine and on `NUMA=1`.
