# ticket-github-sync: sync local tickets with GitHub Issues and origin/tickets

**Date**: 2027-01-01
**Status**: Implemented

## Problem

Local tickets on `refs/heads/tickets` (`docs/design/261225/ticket-system.md`)
solve concurrent multi-agent claiming via atomic git ref CAS, work offline in
sandboxed terminals, and auto-close on trunk merges. However, they are invisible
on GitHub: there is no web or mobile UI to browse or file issues, PRs cannot
reference `#N`, and a second machine does not share the `tickets` branch.

Replacing local tickets with GitHub Issues would sacrifice atomic CAS claiming,
offline/sandboxed access, agent session ownership, worktree/branch binding, and
48-hour claim lapse.

## Goals and non-goals

Goals:

- Keep `refs/heads/tickets` as the single execution source of truth for agents.
- Sync `refs/heads/tickets` across machines through `origin/tickets` with
  fast-forward safety (never silently overwriting diverged histories).
- Mirror local ticket lifecycle to GitHub Issues (`[T-NNNN]` title, labels,
  managed status block, auto-close on `done`/`wontfix`, reopen on `reopen`).
- Import newly filed GitHub Issues (web/mobile/external) once into local
  `tickets` and stamp them with `<!-- ours-ticket: T-NNNN -->`.
- Remain strictly idempotent (zero GitHub writes when already in sync) and
  crash-safe (recovering existing `<!-- ours-ticket: T-NNNN -->` markers instead
  of creating duplicate issues).
- Support `--dry-run` preview and default to mirroring active tickets only
  (avoiding historical closed-ticket spam unless `--include-closed` is passed).

Non-goals:

- Real-time bidirectional state sync (avoids split-brain conflicts).
- Replacing `Ticket: T-NNNN` commit trailers or local `post-merge` hooks.
- Automatic GitHub Actions webhook triggering in v1 (manual `./ours ticket sync`
  first).

## Design

### Data model extension

`tools/ours/ticket/model.py` adds an optional header field `github` (`int |
None`, rendered as `github: #42` only when set). Existing ticket files without
`github:` parse identically with `github = None`, preserving byte-for-byte
compatibility.

### Single-owner field boundaries

| Concern | Owner | Sync direction |
|---|---|---|
| New web/external bug reports | GitHub Issues | GitHub -> local (one-time import) |
| Agent execution state, owner, branch, due, commit | Local `tickets` | Local -> GitHub (mirror) |
| Cross-machine ticket history | `origin/tickets` | Fetch FF -> sync -> push |
| Human-written text & custom labels on GitHub | GitHub Issues | Preserved outside managed markers |

### Managed status block and crash recovery

Each mirrored GitHub Issue embeds a delimited block:

```markdown
<!-- ours-ticket-status:start -->
...
<!-- ours-ticket: T-0124 -->
<!-- ours-ticket-status:end -->
```

Re-syncing replaces only the bytes inside the markers, preserving any human
prose above or below. If a previous run created an issue on GitHub and crashed
before committing `github: #N` to `refs/heads/tickets`, the next run finds the
`<!-- ours-ticket: T-NNNN -->` marker and links it rather than creating a
duplicate.

### Conflict protection

- **Diverged `origin/tickets`**: if neither local `tickets` nor `origin/tickets`
  is an ancestor of the other, `sync` stops with an explicit error rather than
  force-pushing or dropping commits.
- **Manually closed GitHub Issue**: if a ticket is still active locally while
  its linked GitHub Issue is closed, `sync` reports a conflict instead of
  silently reopening (resolved via `./ours ticket wontfix` or `--force-reopen`).

## Alternatives considered

- **Replace local tickets with GitHub Issues**: breaks atomic CAS claiming,
  sandbox/offline execution, agent session IDs, worktree binding, and 48h lapse.
- **Bidirectional state sync**: ambiguous ownership causes ping-pong overwrites
  when an issue and local ticket change concurrently.
- **Git-only push of `tickets` branch without Issues**: solves multi-machine
  sync, but gives no web/mobile triage UI or PR `#N` linking.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1 Source of truth | GitHub Issues; bidirectional; local `tickets` + mirror | Local `tickets` + one-way sync | - | Local `tickets` + sync, 2027-01-01 |
| D2 Initial backfill scope | All 133 tickets; active 59 only (`--include-closed` opt-in) | Active only | - | Active only, 2027-01-01 |
| D3 Trigger mode (v1) | Manual `./ours ticket sync`; GitHub Action | Manual CLI first | - | Manual CLI first, 2027-01-01 |

## Testing and verification

- Unit tests in `tools/ours/tests/test_ticket_sync.py` covering backward-compat
  model parsing, `origin/tickets` FF pull/push and divergence detection, GitHub
  intake import, local-to-GitHub create/update/close/reopen, crash-recovery
  dedup, human-body and custom-label preservation, manual-close conflict guard,
  and `--dry-run`.
- Existing suites: `test_ticket.py`, `test_landed.py`, `test_nightly.py`,
  `test_cli.py`, `test_agents.py`, `test_layout.py`.
- Live read-only `./ours ticket sync --dry-run` against `ours-dev/ours`.

## Open questions

- Whether to add a scheduled or push-triggered GitHub Action once manual sync
  has run cleanly in practice.
