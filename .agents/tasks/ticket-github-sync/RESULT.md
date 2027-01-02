# ticket-github-sync: local tickets synced with GitHub Issues and origin/tickets

**Date**: 2027-01-01

## Delivered

- Extended `tools/ours/ticket/model.py` with backward-compatible optional
  `github` field (`github: #N`) and `link_github()` transition.
- Added `tools/ours/ticket/sync.py` (`./ours ticket sync`) covering:
  - fast-forward fetch and non-force push of `refs/heads/tickets` via `origin`,
    with divergence refusal;
  - one-time intake of unlinked open GitHub Issues into local `tickets`;
  - idempotent mirroring of local ticket titles, managed labels, delimited
    status blocks, and close/reopen lifecycle (preserving human prose and custom
    labels);
  - crash-recovery re-linking via `<!-- ours-ticket: T-NNNN -->` markers and
    manual-close conflict protection.
- Wired `ours ticket sync` into `tools/ours/cli.py` and `.agents/TOOLS.md`.
- Added unit tests in `tools/ours/tests/test_ticket_sync.py`.

## Verification

- `./ours check agents` and `./ours check docs`: 0 violations.
- `test_ticket_sync.py`, `test_ticket.py`, `test_landed.py`, `test_nightly.py`,
  `test_cli.py`, `test_agents.py`, `test_layout.py`: 161/161 passed.
- Live read-only `./ours ticket sync --dry-run` against `ours-dev/ours`:
  planned 12 managed labels, 59 active GitHub Issues, and `origin/tickets` push
  without touching remote state.

## Deviations from the design

None.

## Found along the way

- Local `T-0007` and `T-0020` (`./ours worktree --help` traceback) were already
  resolved by the `ours wt` refactor and can be closed when ready.

## Not done

- Initial live `ours ticket sync` execution (awaits explicit user trigger).
- Optional GitHub Action automation (deferred to v2 after manual runs prove
  clean).
