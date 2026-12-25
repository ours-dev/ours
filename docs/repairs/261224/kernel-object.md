# kernel-object outstanding repairs

## 1. BtiStress can see no pin refused after the last handle closed

**Severity**
Low: a test's own timing, as far as known; it fails `verify` when it happens.

**Symptom**
`BtiStress.RacesDoNotBreakEachOther` failed once in two runs of the `low-mem`
profile (2 CPUs, 128 MiB, dbg) on 2026-12-24:
`bti_stress_test.cpp:377: state->pins_refused.load() > 0 is false: no pin was
refused after the last handle closed`.

**Cause**
Not established. The check needs the pinning thread to still be pinning when
the other thread closes the BTI's last handle; with two CPUs that overlap may
not happen.

**Change**
Make the overlap certain rather than likely (the closer waits for the pinner,
and the pinner keeps going until it has seen a refusal or a bound), after
confirming that is what happened.

**Reference**
None, this project's own test.

**Acceptance**
`./ours test --profile low-mem --repeat 20` passes.
