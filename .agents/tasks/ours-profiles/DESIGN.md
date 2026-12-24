# ours-profiles: one declaration of the machines and variants

**Date**: 2026-12-24
**Status**: Accepted

## Problem
A machine and what to run on it were written in four places: env lists in
`build/verify/BUILD.gn`, environment variables in `nightly.yaml`, flags of
`./ours test`, and whatever a shell had exported.

## Goals and non-goals
A profile is an emulator configuration and the variants to run, declared once
and read by every entry. Renaming and regrouping the scripts is a later step.

## Design
`build/profiles.json` lists profiles and sets; `scripts/profiles.py` reads and
validates it.

| Entry | What it does with a profile |
|---|---|
| `./ours test --profile P` | `boot_check.py --profile P`: build, boot, run |
| the same, sanitized host tests | the ninja step `host_tests_<kind>` |
| the same, a set | the ninja group `build/verify:<set>` |
| `//build/verify` | GN reads the file: a step `boot_<P>`, a group per set |
| `./ours emu start --profile P` | its machine and build directory |

- A profile's machine wins over the environment, a flag over both. `default`
  states no machine, so `SMP=1 ./ours test` still means what it did. The GN
  steps drop the shell's machine variables.
- Profiles that build with `gn_args` go to `<out>/verify-<name>`, shared by
  every profile with the same arguments and by the GN steps.
- GN chains the boots in the file's order, so a set's boots must be the first
  of the file; `profiles.py` refuses a set that skips one.
- A new run name in the file must be taught to both `profiles.py` and GN.

## Alternatives considered
- Declare the profiles in GN and ask `gn desc`: a build directory is needed to
  list them, and Python reads them back through JSON anyway.
- Run everything from Python: loses ninja's "unchanged since it passed".

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where declared | (a) JSON read by GN and Python; (b) GN; (c) Python | (a) | | (a), 2026-12-24 |

## Testing and verification
`scripts/test_profiles.py`, `test_boot_check.py`, `test_ours_cli.py`,
`test_verify_run.py`, `test_emu.py`; the `full` set run for real.

## Open questions
- A `product` key, when a second architecture boots.
