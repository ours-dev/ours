# ours-cli outstanding repairs

## 1. `./ours worktree --help` ends in a traceback

**Severity**
Low: a developer tool, and nothing is created.

**Symptom**
`./ours worktree --help` prints a Python traceback instead of its usage.

**Cause**
The command takes its first argument as a branch name and has no handling of
`--help`.

**Change**
Parse the arguments with `argparse`, as the other commands do.

**Reference**
None, this project's own design.

**Acceptance**
`./ours worktree --help` prints the usage and exits 0.
