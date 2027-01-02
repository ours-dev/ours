# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Sync local `refs/heads/tickets` with `origin/tickets` and GitHub Issues.

    ./ours ticket sync                  sync origin/tickets + GitHub Issues
    ./ours ticket sync --dry-run        preview all changes without writing
    ./ours ticket sync T-0124 ...       mirror only specific ticket(s)
    ./ours ticket sync --include-closed also create Issues for historical closed tickets
    ./ours ticket sync --no-github      sync only the git `tickets` branch
    ./ours ticket sync --no-git         sync only GitHub Issues (skip git fetch/push)
    ./ours ticket sync --force-reopen   reopen GitHub Issues closed outside local tickets

Design: .agents/tasks/ticket-github-sync/DESIGN.md.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
from typing import Callable

from ours.common.gitdiff import git_env
from . import model, run as tickets, store

AGENT = "agents/github/sync"
GH_TIMEOUT = 30
ISSUE_LIMIT = 1000
LABEL_LIMIT = 200

STATUS_START = "<!-- ours-ticket-status:start -->"
STATUS_END = "<!-- ours-ticket-status:end -->"
MARKER_RE = re.compile(r"<!--\s*ours-ticket:\s*(T-\d{4,})\s*-->")
BLOCK_RE = re.compile(
    re.escape(STATUS_START) + r".*?" + re.escape(STATUS_END),
    re.S,
)
ISSUE_URL_RE = re.compile(r"/issues/(\d+)\b")

MANAGED_PREFIXES = ("state:", "severity:", "module:")
LABEL_COLORS = {
    "ticket": "1d76db",
    "state:open": "0e8a16",
    "state:claimed": "fbca04",
    "state:blocked": "d93f0b",
    "state:done": "6f42c1",
    "state:wontfix": "cfd3d7",
    "severity:High": "b60205",
    "severity:Medium": "d93f0b",
    "severity:Low": "0075ca",
}
DEFAULT_MODULE_COLOR = "5319e7"

Gh = Callable[..., str]


class SyncError(RuntimeError):
    """GitHub or git remote synchronization failed."""


class _AlreadyLinked(Exception):
    """Another writer already imported or linked this GitHub Issue."""


@dataclass(frozen=True)
class Issue:
    number: int
    state: str          # "OPEN" or "CLOSED"
    state_reason: str   # "COMPLETED", "NOT_PLANNED", "REOPENED", or ""
    title: str
    body: str
    labels: tuple[str, ...]
    url: str = ""


def _normalize_newlines(text: str) -> str:
    return text.replace("\r\n", "\n").replace("\r", "\n")


def gh(*args: str, cwd: Path | None = None) -> str:
    try:
        done = subprocess.run(
            ["gh", *args],
            cwd=cwd or Path.cwd(),
            capture_output=True,
            encoding="utf-8",
            errors="replace",
            timeout=GH_TIMEOUT,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        raise SyncError(f"gh {' '.join(args[:2])}: {error}") from error
    if done.returncode != 0:
        msg = (done.stderr.strip().splitlines() or [done.stdout.strip() or "failed"])[-1]
        raise SyncError(f"gh {' '.join(args[:2])}: {msg}")
    return done.stdout


def top_module(module: str) -> str:
    head = module.strip().split("/", 1)[0].lower()
    cleaned = re.sub(r"[^a-z0-9._-]+", "-", head).strip("-")
    return cleaned or "general"


def is_managed_label(label: str) -> bool:
    return label == "ticket" or label.startswith(MANAGED_PREFIXES)


def desired_labels(ticket: model.Ticket) -> set[str]:
    return {
        "ticket",
        f"state:{ticket.state}",
        f"severity:{ticket.severity}",
        f"module:{top_module(ticket.module)}",
    }


def infer_from_labels(labels: tuple[str, ...]) -> tuple[str, str]:
    severity = "Medium"
    module = "general"
    for label in labels:
        if label.startswith("severity:"):
            candidate = label.split(":", 1)[1].strip()
            if candidate in model.SEVERITIES:
                severity = candidate
        elif label.startswith("module:"):
            candidate = label.split(":", 1)[1].strip()
            if candidate:
                module = candidate
    return severity, module


def extract_ticket_id(body: str) -> str | None:
    match = MARKER_RE.search(body or "")
    return match.group(1) if match else None


def issue_title(ticket: model.Ticket) -> str:
    return f"[{ticket.name}] {ticket.title}"


def status_block(ticket: model.Ticket) -> str:
    owner = ticket.owner or model.ABSENT
    branch = ticket.branch or model.ABSENT
    commit = ticket.commit[:12] if ticket.commit else model.ABSENT
    return "\n".join([
        STATUS_START,
        "---",
        "| Field | Value |",
        "|---|---|",
        f"| Ticket | `{ticket.name}` |",
        f"| State | `{ticket.state}` |",
        f"| Severity | `{ticket.severity}` |",
        f"| Module | `{ticket.module}` |",
        f"| Due | `{ticket.due}` |",
        f"| Owner | `{owner}` |",
        f"| Branch | `{branch}` |",
        f"| Commit | `{commit}` |",
        f"<!-- ours-ticket: {ticket.name} -->",
        STATUS_END,
    ])


def render_new_issue_body(ticket: model.Ticket) -> str:
    detail = _normalize_newlines(ticket.detail).strip()
    block = status_block(ticket)
    if not detail or detail == "None":
        return block
    return f"{detail}\n\n{block}"


def merge_managed_body(existing_body: str, ticket: model.Ticket) -> str:
    normalized = _normalize_newlines(existing_body or "")
    block = status_block(ticket)
    if BLOCK_RE.search(normalized):
        return BLOCK_RE.sub(lambda _: block, normalized, count=1)
    prefix = normalized.rstrip()
    return f"{prefix}\n\n{block}" if prefix else block


def parse_created_issue_number(output: str) -> int:
    match = ISSUE_URL_RE.search(output)
    if not match:
        raise SyncError(f"could not parse GitHub issue number from: {output.strip()!r}")
    return int(match.group(1))


def list_issues(ask: Gh) -> list[Issue]:
    raw = json.loads(ask(
        "issue", "list",
        "--state", "all",
        "--limit", str(ISSUE_LIMIT),
        "--json", "number,state,stateReason,title,body,labels,url",
    ))
    found = [
        Issue(
            number=int(entry["number"]),
            state=str(entry.get("state", "OPEN")).upper(),
            state_reason=str(entry.get("stateReason") or ""),
            title=str(entry.get("title", "")),
            body=_normalize_newlines(str(entry.get("body") or "")),
            labels=tuple(str(lbl["name"]) for lbl in entry.get("labels", ())),
            url=str(entry.get("url", "")),
        )
        for entry in raw
    ]
    return sorted(found, key=lambda item: item.number)


def list_labels(ask: Gh) -> set[str]:
    raw = json.loads(ask("label", "list", "--limit", str(LABEL_LIMIT), "--json", "name"))
    return {str(entry["name"]) for entry in raw}


def ensure_labels(ask: Gh, wanted: set[str], existing: set[str], dry_run: bool) -> list[str]:
    created: list[str] = []
    for name in sorted(wanted - existing):
        color = LABEL_COLORS.get(name, DEFAULT_MODULE_COLOR)
        desc = f"Managed by ours ticket sync ({name})"
        if not dry_run:
            ask("label", "create", name, "--color", color, "--description", desc, "--force")
        existing.add(name)
        created.append(name)
    return created


def _run_git(cwd: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args],
        cwd=cwd,
        env=git_env(),
        capture_output=True,
        encoding="utf-8",
        errors="replace",
    )


def _ref_oid(cwd: Path, ref: str) -> str:
    done = _run_git(cwd, "rev-parse", "--verify", "--quiet", ref)
    return done.stdout.strip() if done.returncode == 0 else ""


def _is_ancestor(cwd: Path, old: str, new: str) -> bool:
    return _run_git(cwd, "merge-base", "--is-ancestor", old, new).returncode == 0


def pull_tickets_branch(cwd: Path, remote: str = "origin", dry_run: bool = False) -> str:
    """Fast-forwards local `refs/heads/tickets` from `<remote>/tickets` when behind.
    Raises SyncError if local and remote have diverged."""
    if _run_git(cwd, "remote", "get-url", remote).returncode != 0:
        return "no-remote"
    remote_ref = f"refs/remotes/{remote}/tickets"
    fetched = _run_git(cwd, "fetch", remote, f"+{store.BRANCH}:{remote_ref}")
    if fetched.returncode != 0:
        stderr = fetched.stderr.strip()
        if "couldn't find remote ref" in stderr or "not found" in stderr.lower():
            return "no-remote-branch"
        raise SyncError(f"git fetch {remote} tickets: {stderr}")
    remote_oid = _ref_oid(cwd, remote_ref)
    if not remote_oid:
        return "no-remote-branch"
    local_oid = _ref_oid(cwd, store.BRANCH)
    if local_oid == remote_oid:
        return "up-to-date"
    if not local_oid or _is_ancestor(cwd, local_oid, remote_oid):
        if dry_run:
            return f"would fast-forward local tickets to {remote}/{remote_oid[:9]}"
        swap = _run_git(cwd, "update-ref", store.BRANCH, remote_oid, local_oid)
        if swap.returncode != 0:
            raise SyncError(f"git update-ref tickets: {swap.stderr.strip()}")
        return f"fast-forwarded local tickets to {remote_oid[:9]}"
    if _is_ancestor(cwd, remote_oid, local_oid):
        return "ahead"
    raise SyncError(
        f"local tickets ({local_oid[:9]}) and {remote}/tickets ({remote_oid[:9]}) "
        "have diverged; resolve before syncing"
    )


def push_tickets_branch(cwd: Path, remote: str = "origin", dry_run: bool = False) -> str:
    """Pushes local `refs/heads/tickets` to `<remote>` if ahead (never force-pushes)."""
    if _run_git(cwd, "remote", "get-url", remote).returncode != 0:
        return "no-remote"
    local_oid = _ref_oid(cwd, store.BRANCH)
    if not local_oid:
        return "no-local-tickets"
    remote_oid = _ref_oid(cwd, f"refs/remotes/{remote}/tickets")
    if local_oid == remote_oid:
        return "up-to-date"
    if dry_run:
        return f"would push tickets ({local_oid[:9]}) to {remote}"
    pushed = _run_git(cwd, "push", remote, f"{store.BRANCH}:{store.BRANCH}")
    if pushed.returncode != 0:
        raise SyncError(f"git push {remote} tickets: {pushed.stderr.strip()}")
    return f"pushed tickets ({local_oid[:9]}) to {remote}"


def sync_github(
    tree: store.Store,
    ask: Gh,
    now: datetime,
    *,
    dry_run: bool = False,
    include_closed: bool = False,
    force_reopen: bool = False,
    only_numbers: set[int] | None = None,
) -> tuple[list[str], int]:
    """Synchronizes local tickets with GitHub Issues.
    Returns `(report_lines, conflict_count)`."""
    lines: list[str] = []
    conflicts = 0
    issues = list_issues(ask)
    by_number: dict[int, Issue] = {issue.number: issue for issue in issues}
    by_marker: dict[str, Issue] = {}
    for issue in issues:
        marker = extract_ticket_id(issue.body)
        if marker and marker not in by_marker:
            by_marker[marker] = issue

    existing_labels = list_labels(ask)
    all_tickets = tickets.tickets(tree.read())
    linked_numbers = {t.github for t in all_tickets if t.github is not None}

    # Phase 1: GitHub -> local intake (open issues not linked to any ticket).
    if only_numbers is None:
        for issue in issues:
            if issue.state != "OPEN":
                continue
            if issue.number in linked_numbers or extract_ticket_id(issue.body):
                continue
            severity, module = infer_from_labels(issue.labels)
            if dry_run:
                lines.append(f"would import GitHub #{issue.number} ({severity}, {module}): {issue.title}")
                continue
            source = f"github:#{issue.number}"

            def import_change(files, issue=issue, severity=severity, module=module, source=source):
                for existing in tickets.tickets(files):
                    if existing.github == issue.number or existing.source == source:
                        raise _AlreadyLinked
                return tickets.opening(
                    files, issue.title, module, severity, issue.body or "None",
                    source, AGENT, now, github=issue.number,
                )

            try:
                imported = tree.transact(import_change)
            except _AlreadyLinked:
                continue
            linked_numbers.add(issue.number)
            by_marker[imported.name] = issue
            lines.append(f"imported GitHub #{issue.number} -> {imported.name}: {imported.title}")

    # Re-read after imports so Phase 2 sees newly imported tickets too.
    all_tickets = tickets.tickets(tree.read())
    selected = [
        t for t in all_tickets
        if (only_numbers is None or t.number in only_numbers)
    ]

    # Collect all needed managed labels up front so we create each once.
    needed_labels: set[str] = set()
    for ticket in selected:
        should_mirror = (
            ticket.github is not None
            or ticket.name in by_marker
            or include_closed
            or ticket.state not in model.CLOSED
        )
        if should_mirror:
            needed_labels |= desired_labels(ticket)
    created_labels = ensure_labels(ask, needed_labels, existing_labels, dry_run)
    if created_labels:
        verb = "would create" if dry_run else "created"
        lines.append(f"{verb} labels: {', '.join(created_labels)}")

    # Phase 2: Local -> GitHub mirror.
    for ticket in selected:
        if ticket.github is None and ticket.name not in by_marker:
            if ticket.state in model.CLOSED and not include_closed:
                continue
            title = issue_title(ticket)
            body = render_new_issue_body(ticket)
            labels = sorted(desired_labels(ticket))
            if dry_run:
                lines.append(f"would create GitHub Issue for {ticket.name} ({ticket.state}): {title}")
                continue
            create_args = ["issue", "create", "--title", title, "--body", body]
            for lbl in labels:
                create_args += ["--label", lbl]
            number = parse_created_issue_number(ask(*create_args))

            def link_change(files, num=ticket.number, gh_num=number):
                current = tickets.load(files, num)
                after = model.link_github(current, AGENT, now, gh_num)
                return tickets.written(files, after), tickets.message(after), after

            ticket = tree.transact(link_change)
            by_number[number] = Issue(number, "OPEN", "", title, body, tuple(labels))
            lines.append(f"created GitHub #{number} for {ticket.name}: {ticket.title}")
            # If created for a closed ticket (--include-closed), close it immediately below.

        elif ticket.github is None and ticket.name in by_marker:
            recovered = by_marker[ticket.name]
            if dry_run:
                lines.append(f"would link {ticket.name} -> existing GitHub #{recovered.number}")
                ticket = model.link_github(ticket, AGENT, now, recovered.number)
            else:
                def recover_change(files, num=ticket.number, gh_num=recovered.number):
                    current = tickets.load(files, num)
                    after = model.link_github(current, AGENT, now, gh_num)
                    return tickets.written(files, after), tickets.message(after), after

                ticket = tree.transact(recover_change)
                lines.append(f"linked {ticket.name} -> existing GitHub #{recovered.number}")

        if ticket.github is None:
            continue
        issue = by_number.get(ticket.github)
        if issue is None:
            lines.append(f"warning: {ticket.name} links to GitHub #{ticket.github}, which was not found")
            continue

        # Manual-close conflict guard: do not silently reopen a human-closed issue.
        if ticket.state not in model.CLOSED and issue.state == "CLOSED" and not force_reopen:
            conflicts += 1
            lines.append(
                f"CONFLICT {ticket.name} (#{issue.number}): {ticket.state} locally, "
                "but CLOSED on GitHub (run `./ours ticket wontfix` or `sync --force-reopen`)"
            )
            continue

        want_title = issue_title(ticket)
        want_body = merge_managed_body(issue.body, ticket)
        want_labels = desired_labels(ticket)
        current_managed = {lbl for lbl in issue.labels if is_managed_label(lbl)}
        to_add = sorted(want_labels - current_managed)
        to_remove = sorted(current_managed - want_labels)

        edit_args: list[str] = []
        changes: list[str] = []
        if issue.title != want_title:
            edit_args += ["--title", want_title]
            changes.append("title")
        if issue.body != want_body:
            edit_args += ["--body", want_body]
            changes.append("status")
        for lbl in to_add:
            edit_args += ["--add-label", lbl]
        for lbl in to_remove:
            edit_args += ["--remove-label", lbl]
        if to_add or to_remove:
            changes.append("labels")

        if edit_args:
            if dry_run:
                lines.append(f"would update GitHub #{issue.number} ({ticket.name}): {', '.join(changes)}")
            else:
                ask("issue", "edit", str(issue.number), *edit_args)
                lines.append(f"updated GitHub #{issue.number} ({ticket.name}): {', '.join(changes)}")

        if ticket.state in model.CLOSED and issue.state == "OPEN":
            reason = "completed" if ticket.state == "done" else "not planned"
            commit_note = f" ({ticket.commit[:12]})" if ticket.commit else ""
            comment = f"Closed locally as `{ticket.state}`{commit_note} (`{ticket.name}`)."
            if dry_run:
                lines.append(f"would close GitHub #{issue.number} ({ticket.name}, {reason})")
            else:
                ask("issue", "close", str(issue.number), "--reason", reason, "--comment", comment)
                lines.append(f"closed GitHub #{issue.number} ({ticket.name}, {reason})")
        elif ticket.state not in model.CLOSED and issue.state == "CLOSED" and force_reopen:
            if dry_run:
                lines.append(f"would reopen GitHub #{issue.number} ({ticket.name})")
            else:
                ask("issue", "reopen", str(issue.number))
                lines.append(f"reopened GitHub #{issue.number} ({ticket.name})")

    return lines, conflicts


def main(
    argv: list[str],
    ask: Gh | None = None,
    now: datetime | None = None,
    cwd: Path | None = None,
) -> int:
    parser = argparse.ArgumentParser(
        prog="ours ticket sync",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("tickets", nargs="*", metavar="T-NNNN",
                        help="optional ticket id(s) to mirror (skips GitHub intake)")
    parser.add_argument("--dry-run", action="store_true",
                        help="preview actions without modifying local tickets, git remote, or GitHub")
    parser.add_argument("--include-closed", action="store_true",
                        help="also create GitHub Issues for historical done/wontfix tickets")
    parser.add_argument("--force-reopen", action="store_true",
                        help="reopen GitHub Issues that are closed while still active locally")
    parser.add_argument("--no-git", action="store_true",
                        help="skip fetching and pushing origin/tickets")
    parser.add_argument("--no-github", action="store_true",
                        help="skip GitHub Issues sync (only sync origin/tickets)")
    parser.add_argument("--remote", default="origin",
                        help="git remote for the tickets branch (default: origin)")
    args = parser.parse_args(argv)

    cwd = cwd or Path.cwd()
    now = now or datetime.now().astimezone().replace(microsecond=0)
    ask_fn: Gh = ask or (lambda *a: gh(*a, cwd=cwd))

    try:
        only_numbers = {tickets.ticket_number(t) for t in args.tickets} if args.tickets else None
        report: list[str] = []
        conflicts = 0

        if not args.no_git:
            pull_status = pull_tickets_branch(cwd, remote=args.remote, dry_run=args.dry_run)
            if pull_status not in ("up-to-date", "ahead", "no-remote", "no-remote-branch"):
                report.append(f"git: {pull_status}")

        if not args.no_github:
            gh_lines, conflicts = sync_github(
                store.Store(cwd),
                ask_fn,
                now,
                dry_run=args.dry_run,
                include_closed=args.include_closed,
                force_reopen=args.force_reopen,
                only_numbers=only_numbers,
            )
            report.extend(gh_lines)

        if not args.no_git:
            push_status = push_tickets_branch(cwd, remote=args.remote, dry_run=args.dry_run)
            if push_status not in ("up-to-date", "no-remote", "no-local-tickets"):
                report.append(f"git: {push_status}")

        print("\n".join(report) or "sync: already up to date")
        return 1 if conflicts else 0
    except (SyncError, model.Refused, model.RecordError, store.StoreError, OSError) as error:
        print(f"ticket sync: {error}", file=sys.stderr)
        return 1
