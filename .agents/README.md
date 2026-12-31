# .agents Maintenance Guide

`.agents/` is the tool-agnostic source of truth for agent skills, task
records, evaluations, and tool catalogs. Standing rules and the
directory overview live in `../AGENTS.md`.

## Skills

- Add each skill as `skills/<name>/SKILL.md` (or inside an existing
  group such as `skills/engineering/` or `skills/language/`).
- Expose every skill under `../.claude/skills/` with a relative symlink
  (`ln -s ../../.agents/skills/<path> .claude/skills/<name>`).
  `./ours ci check` (`skill-links`) enforces 1-to-1 parity and
  rejects missing or broken symlinks.
- Whenever you add a skill or change its `description`, add positive and
  boundary cases to `evals/skill_triggers.json` and verify triggering
  per `evals/README.md`. `./ours check agents` rejects a skill without a
  case, unless it sets `disable-model-invocation`.

## Tasks

- `./ours tasks` lists them, from the documents themselves. Do not write
  an index file: it would go stale and conflict between worktrees.
- Keep active tasks under `tasks/<topic>/` using the skeletons and
  headings in `tasks/TEMPLATE.md`.
- Once a task finishes and `RESULT.md` is written, move its directory to
  `tasks/archive/<YYMM>/<topic>/` so `tasks/` stays focused on active
  work. Accepted long-lived designs graduate to
  `../docs/design/<YYMMDD>/<topic>.md`.
- `./ours tasks --finished` names the tasks ready for that, with the
  `git mv` command and the number of files outside the task that cite
  its path, which have to follow it. It moves nothing. It lists apart
  the tasks whose documents do not say they are finished: correct the
  `**Status**` line first, to `Implemented` or `Abandoned` with no text
  after it, or to `Superseded by <path>`.
- Both active and archived task documents are validated by
  `./ours check docs`.

## Client Integration & Verification

- `../.claude/settings.json` — shared Claude Code / Desktop hooks
  (incremental `clang-format`, `gn format`, `lint_docs`, git hooks,
  tickets for nightly CI failures) and the `clangd-lsp` plugin.
- `../.claude/settings.local.json` — machine-local `ENABLE_LSP_TOOL` and
  `PATH` putting `prebuilt/clang/llvm-23/bin` first (not committed).
- `../.mcp.json` — live `lldb` MCP server (`tools/ours/emu/lldb_mcp.py`).
- Before committing changes under `.agents/`, run
  `./ours check docs <changed-files>` and
  `./ours ci check --base HEAD~1` to verify document layout,
  skill symlinks, and script unit tests.
