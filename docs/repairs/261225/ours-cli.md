# ours-cli outstanding repairs

## 1. The document check refuses statuses that the task template asks for

**Severity**
Low: the tool and the template disagree; nothing in the kernel is wrong.

**Symptom**
A new `PLAN.md` with `**Status**: In Progress`, which `.agents/tasks/TEMPLATE.md` lists, fails `./ours check` and `./ours commit`: `header: the first lines need '**Status**: Proposed | Accepted | Implemented | Abandoned'`.

**Cause**
`tools/ours/check/docs.py` holds one `STATUSES` tuple for both `DESIGN.md` and `PLAN.md`. The template gives each kind its own list: `Proposed`, `Accepted`, `Superseded` for a design, and `Proposed`, `In Progress`, `Done`, `Dropped` for a plan. So `Superseded`, `In Progress`, `Done` and `Dropped` are all refused.

**Change**
Make the two agree: either the check keeps a list per kind, as the template writes them, or the template takes the check's list. Which one is not decided.

**Reference**
None, this project's own design.

**Acceptance**
A new document using each status the template lists for its kind passes `./ours check`.
