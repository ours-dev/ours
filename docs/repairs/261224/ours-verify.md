# ours-verify outstanding repairs

## 1. The boot check misses a report the lockup detector starts itself

**Severity**
Medium: the boot still fails on the panic, but the report is not collected or
summarised.

**Symptom**
Latent until a CPU stops its heartbeat during a `./ours test` boot. The image's
line then carries no `lockup report, ...` and no per-CPU blocks under it.

**Cause**
`REPORT_HEADER` in `tools/ours/test/boot.py` matches
`cpuN took no tick for N s`. The kernel prints
`cpuN had no heartbeat for N s, found by cpuM; each CPU's state follows`
(`kernel/lib/lockup_detector/src/report.cpp`). `tools/ours/test/verdict.py`
already has the current wording, so the two patterns have drifted apart.

**Change**
Keep one `REPORT_HEADER` and `REPORT_BLOCK` in `test/serial_log.py` for both.
The verify skill's "Reading a lockup report" quotes the old wording too.

**Reference**
None, this project's own tooling.

**Acceptance**
A unit test feeds `Boot` the kernel's header line and gets a lockup report.
