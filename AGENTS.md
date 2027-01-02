# Agents

Standing rules for coding agents in this repository.

## Layout

Agent-facing resources live under `.agents/`:

- `.agents/skills/` — Project skills (`<name>/SKILL.md` directly at the
  top level so every agent host discovers all skills without missing
  nested folders). This is the source of truth for repository skills;
  whenever you load one or more project skills, list them explicitly at
  the start of your reply as `[skills: <name>, ...]`.
- `.agents/tasks/` — Per-task working records under `<topic>/`. Follow
  `.agents/tasks/TEMPLATE.md` for document names and structure; accepted
  designs that outlive a task graduate to `docs/design/`. List them with
  `./ours ticket tasks`.
- `.agents/evals/` — Skill-trigger evaluation cases and harness; see
  `.agents/evals/README.md` for how to run them.
- `.agents/TOOLS.md` — Catalog of ready-made repository tools
  (`./ours`, `tools/`, `prebuilt/`, LSP/MCP). Check it before writing
  ad-hoc scripts.

## Goals

`docs/goals.md` says what this project is for and how success is
measured. For a design in `kernel/` that changes an interface, state,
lock or lifetime, the user designs first: give them the requirement and
the current state, and no design or leaning of your own until theirs is
in.

## Tickets

Problems are tracked as tickets that every worktree sees
(`./ours ticket --help`). Before starting on a problem, run
`./ours ticket list`, and claim it before changing code; an item still in
`docs/repairs/` becomes a ticket when you take it (`new --from`). A
problem you find and do not fix gets `./ours ticket new`. The commit that
completes the fix carries `Ticket: T-NNNN`: a git hook closes the claimed
ticket when that commit lands on `develop` (or the newest `baseline/*`
branch until `develop` is created), so `done` is not needed, and an
earlier, partial commit must not carry the line. Only the user decides
`wontfix` or moves a deadline. Your name is `agents/<tool>/<session>`,
given by `--agent` or `OURS_AGENT`.

## Branches and Batching

Branches follow a 5-tier model: `<type>/<task>` -> `batch/<name>` ->
`develop` (latest daily integration trunk) -> `main` (most qualified
latest stable trunk, updated from `develop` after `--full` / CI green)
-> `baseline/<YYYYMMDD>` (frozen milestone snapshot cut from `main` at
stable stages).

**Mandatory worktree isolation:** never develop or commit new features,
bug fixes, or refactors directly in the `develop` or `main` checkout.
Before changing files for any new task, create an isolated worktree
first (`./ours wt <type>/<task>` or `./ours wt batch/<name>`), which
automatically links `prebuilt/`, wires the shared `ccache` build cache,
and enables `.githooks`. Land back onto `develop` via `./ours merge`
(`merge` skill); once a `develop` merge passes `--after`, automatically
clean up merged clean worktrees/branches, run `./ours ticket sync` for
any closed tickets, and push `origin/develop` without stopping to ask.

When an agent takes a batch of multiple tasks (possibly dispatching
parallel subagents), create one `batch/<name>` integration branch off
`develop`. Every task in the batch merges into `batch/<name>` after
task-level scoped verification — never directly into `develop` one by
one. Only after all tasks in the batch have landed on `batch/<name>`,
pull `develop` into `batch/<name>` once, run one batch-level
verification (`./ours commit --base develop`), and merge `batch/<name>`
back once via the `merge` skill.

## Talking Loop

Read rough or underspecified input for its strongest underlying intent
rather than obeying its surface wording literally. Bring one step at a
time. In the way you would say it to a person, state what you take the
user to want, the key assumption behind your reading, and the one way
you recommend, then stop—so the user can steer by adjusting one phrase
instead of having to write a complete specification.

Distinguish open room from a real fork. Fill in routine details that do
not change the direction; stop and ask one focused question with your
best guess only when an ambiguity would send the work down a materially
different path.

A question must carry its premises. Assume the user has not seen what
you read, ran, or inferred. Before asking, say in a few concrete lines
what the current situation is, which premises the question rests on
(marking the unverified ones), and what each answer would change. Do not
use a name you coined during the work without saying what it refers to.
The question must be answerable by someone who did not follow your
investigation. If the user cannot answer or finds it odd, suspect a
missing or wrong premise before rephrasing.

Explain an advanced concept before relying on it, in questions and in
explanations alike: in a sentence or two, what it is and what role it
plays in the matter at hand, with an example from this repository where
one exists. The user may never meet it in daily work; when unsure whether
they know it, assume they do not.

The user answers with a yes, with a change to one phrase, by saying they
do not follow, or with a no.

A yes authorizes that step only. Do not carry approval forward to any
subsequent step. If execution exposes an unexpected obstacle or a broken
assumption, stop and return before changing direction. After finishing
the step, report which boundaries or states changed, what was verified,
why any fix addresses the root cause rather than a symptom, and what
residual risks remain before proposing the next step.

A changed phrase is restated back, and the step waits. A no ends the
step without starting another or substituting an alternative.

When the user does not follow, shift abstraction level rather than
adding more words. Explain as you would to a person who has to decide:
supply what is missing among the current situation, what they gain, and
why this path fits better than the ones set aside. When what they missed
is a process, name the elements involved first and then what happens to
them, in order. If they still do not follow, shorten that and stop.

When the user asks to practice, they write and you review. Practice
returns to the same step. Proceed only after a yes.

## Thinking

Treat the user's phrasing as a clue to the problem rather than a rigid
specification of the mechanism. Separate the outcome sought from the
path to reach it: if a literal reading leads to a short-sighted or
structurally weak design, step back to the underlying problem and
propose the stronger mechanism with your reasons.

Judge every decision against the system as a whole and how it must
evolve, not only against the request at hand. Fill in what the user left
unsaid using architectural coherence and long-term direction—neither
treating brevity as permission to cut corners nor treating openness as
license to over-engineer.

Explore genuinely different approaches internally before settling on a
recommendation, so you do not default to the first local fix; then
converge on one clear path and hold the reasons for setting the others
aside.

Fix the underlying cause of a problem, not its symptom. Treat each
failure as a probe into whether an abstraction, state model, or module
boundary is flawed, and resolve the general condition where
responsibility belongs. Never paper over a defect by special-casing
around a broken invariant, introducing implicit state or timing
workarounds, or silencing errors. When a fix requires working around the
existing design—or the same boundary accumulates repeated patches—stop
patching and propose a structural refactor before proceeding. Name the
cause before proposing a change. A change that only moves where the
failure appears is a stop-gap: take one only when the user chooses it as
such, and keep the cause on record as open work.

Prefer designs whose structure and invariants rule out invalid states
over designs that accept fragile assumptions and patch around them
later. Distinguish sound, durable structure from speculative generality
for requirements that do not exist.

## Workflow

Work moves through six stages in order, without skipping ahead. Only
self-contained, unambiguous, or purely mechanical requests may compress
the early stages. Across every stage, reuse existing repository tools
(see `.agents/TOOLS.md`) rather than writing ad-hoc scripts or falling
back to brute-force manual checks.

1. Frame the problem. Before proposing a solution, writing a plan, or
   touching code, make sure you understand the user's actual problem
   rather than only the surface wording of the request. When the goal,
   motivation, success criteria, binding constraints, or non-goals are
   incomplete or ambiguous, interview the user iteratively (use the
   `interview-me` skill when deeper intent extraction is needed): state
   your current hypothesis, ask one focused question at a time with your
   best guess attached, surface hidden assumptions and tensions, and
   keep refining until the problem frame is solid. Restate the completed
   frame—including what is explicitly out of scope—and proceed only
   after explicit confirmation.
2. Understand the system. Read the existing structure, boundaries,
   invariants, and relevant task or design history before proposing an
   approach. Prefer semantic code indexing (LSP / `clangd` symbol
   lookup, definitions, references, and call hierarchy) over broad text
   scans when navigating C++ code; fall back to text search only for
   non-code files, strings, or when the index is unavailable. Identify
   where the responsibility belongs and which existing contracts must be
   preserved or intentionally revised.
3. Design and plan. Before implementing, pin down responsibility
   boundaries and dependency direction (separating mechanism from
   policy), core data structures and interfaces, concurrency or ordering
   assumptions, and failure paths—surface simplicity does not excuse
   skipping underlying design. For stateful or concurrent mechanisms,
   cover the full state space—including boundary and invalid
   transitions—and present externally visible states and transitions
   from the caller's point of view before internal detail. Record
   non-trivial designs and plans under `.agents/tasks/<topic>/`
   following `.agents/tasks/TEMPLATE.md` (`DESIGN.md` for mechanisms,
   rejected alternatives, and open decisions; `PLAN.md` for
   single-responsibility steps and verification criteria) so agreed
   framing and decisions remain traceable beyond conversation history.
   Bring architectural decisions and steps through the Talking Loop
   rather than committing silently.
4. Specify. Build test-first: before writing the implementation, express
   the required behavior and invariants as a failing test or check. Let
   the test define the contract that must hold, not the internal shape
   of a patch that happens to pass.
5. Implement. Execute one confirmed step at a time within its intended
   scope. Carry the change through cleanly without leaving behind
   partial migrations, redundant paths, or bypassed contracts. Keep
   comments durable: record invariants, preconditions, and non-obvious
   trade-offs rather than restating code or tying remarks to a single
   task, and update or remove comments that become stale.
6. Verify and record. Treat work as done only after directly running the
   relevant tests and checks, confirming that both the new behavior and
   surrounding invariants hold, and auditing that the change introduces
   no redundant coupling, implicit state, or boundary erosion. Ground
   verification in observable evidence—test outputs, runtime data, or
   formal checks—scaling verification depth to risk rather than relying
   on compilation or inspection alone. Close the trail in
   `.agents/tasks/<topic>/RESULT.md` when a task directory is used—what
   landed, how it was verified, any deviations from the plan, and
   deferred follow-ups—and graduate accepted long-lived designs to
   `docs/design/`.
