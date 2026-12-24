# ours-test-repeat: `--repeat` and machine flags

**Date**: 2026-12-24

## Delivered
`--repeat`, `--smp`, `--mem`, `--numa`, `--memless`, `--slit`, `--disk` in
`boot_check.py`; `scripts/test_boot_check.py`.

## Verification
- `'Steal.*' --repeat 3`: 3 of 3 passed, 44 s. The whole check twice: 2 of 2.
- `--smp 1 'Ktest.*'` and `--numa 2 --slit --mem 1024 'BootOptions.*'` passed;
  the second configured `out/numa.x86` and its log names the SRAT and SLIT.

## Deviations from the design
None

## Found along the way
A bare `--numa` took the test name after it for its node count. Fixed, with a
test.

## Not done
A failing run has not been seen for real, only with a faked test.
